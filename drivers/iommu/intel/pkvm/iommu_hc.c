// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2026 Google.
 *
 */
#include <asm/kvm_pkvm.h>
#include <linux/dmar.h>
#include <linux/pci.h>
#include "pkvm/mmu.h"
#include "pkvm/vmx/ept.h"
#include "pkvm/memory.h"
#include "pkvm/pkvm.h"
#include "pkvm/debug.h"
#include "../iommu.h"
#include "../pasid.h"

int pkvm_iommu_iec_flush(u64 phys, int index, int mask, bool global)
{
	struct intel_iommu *iommu = iommu_from_phys(phys);

	if (!iommu || !iommu->qi)
		return -EINVAL;

	if (global) {
		qi_global_iec(iommu);
		return 0;
	}

	return qi_flush_iec(iommu, index, mask);
}

int pkvm_iommu_clear_ce(struct clear_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };
	struct dmar_domain *domain;
	int ret;

	if (!iommu)
		return -EINVAL;

	info.iommu = iommu;
	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;

	pkvm_dbg("%s: dev[%x:%x]\n", __func__, data->bus, data->devfn);
	ret = domain_context_clear_one(&info, data->bus, data->devfn, &domain);
	if (!ret && domain)
		pkvm_put_iommu_domain(domain, iommu);

	return ret;
}

static int accept_page_donation(struct intel_iommu *iommu, u64 *donation_page_gpa)
{
	pkvm_spin_lock(&iommu->lock);
	if (*donation_page_gpa && !iommu->donation_page) {
		u64 donation_page_pa = pkvm_host_gpa_to_phys(*donation_page_gpa);

		int ret = pkvm_host_donate_hyp_share_ro(donation_page_pa,
							VTD_PAGE_SIZE, true);

		if (ret) {
			pkvm_spin_unlock(&iommu->lock);
			pkvm_err("iommu%d: failed to write protect donated page(err=%d)!\n",
				 iommu->seq_id, ret);
			return ret;
		}
		iommu->donation_page = __pkvm_va(donation_page_pa);
		*donation_page_gpa = 0ULL;
	}
	pkvm_spin_unlock(&iommu->lock);

	return 0;
}

/* A zero root selects passthrough; anything else must be a domain root. */
static int domain_root_from_gpa(u64 root_gpa, phys_addr_t *root)
{
	*root = 0;
	if (!root_gpa)
		return 0;

	*root = pkvm_host_gpa_to_phys(root_gpa);
	if (!*root || !PAGE_ALIGNED(*root))
		return -EINVAL;

	return 0;
}

static int iommu_set_lm_ce(struct set_lm_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };
	struct dmar_domain *domain;
	phys_addr_t root;
	u16 did = 0;
	int ret;

	if (!iommu || !iommu->root_entry)
		return -EINVAL;

	if (sm_supported(iommu))
		return -EINVAL;

	ret = domain_root_from_gpa(data->root_gpa, &root);
	if (ret)
		return ret;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;
	info.ats_qdep = data->ats_qdep;
	info.ats_supported = data->ats_supported;
	info.ats_enabled = info.ats_supported;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		return ret;

	domain = pkvm_get_iommu_domain(root, iommu, &did);
	if (!domain) {
		pkvm_err("%s: Failed to locate domain with root_gpa: %llx\n",
			 __func__, data->root_gpa);
		return -EINVAL;
	}
	if (domain->use_first_level) {
		pkvm_err("%s: Domain has use_first_level set, expected SL\n", __func__);
		pkvm_put_iommu_domain(domain, iommu);
		return -EINVAL;
	}

	pkvm_dbg("%s: dev[%x:%x], did: %d, pgd: %llx, agaw: %d\n", __func__,
		 data->bus, data->devfn, did, domain->root_pa, domain->agaw);
	ret = domain_context_mapping_one(domain, &info, did);
	if (ret) {
		pkvm_put_iommu_domain(domain, iommu);
		/*
		 * If entry already exists, the host expects
		 * the hypercall to succeed.
		 */
		if (ret == -EEXIST)
			ret = 0;
	}

	return ret;
}

int pkvm_iommu_set_lm_ce(struct set_lm_ce_data *in, struct set_lm_ce_data *out)
{
	int ret = iommu_set_lm_ce(in);

	*out = *in;
	return ret;
}

/*
 * Size of pasid directory in bytes, given the max pasid number
 * A pasid directory entry can address 64 pasids and a pasid
 * directory page holds 512 entries, hence one pasid dir page can
 * address (64 * 512) entries.
 * So pasid_dir_size = (max_pasid / (64 * 512)) * PAGE_SIZE
 *                   => = (max_pasid >> 15) << PAGE_SHIFT
 */
static int pasid_dir_size(u32 max_pasid, unsigned long *size)
{
	if (max_pasid < PASID_TBL_ENTRIES * 512 ||
	    max_pasid > PASID_MAX || !is_power_of_2(max_pasid))
		return -EINVAL;

	*size = max_pasid >> (15 - PAGE_SHIFT);
	return 0;
}

static int iommu_set_sm_ce(struct set_sm_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };
	struct pasid_table table = { 0 };
	phys_addr_t pasid_table_pa;
	unsigned long size;
	int ret;

	if (!iommu || !iommu->root_entry)
		return -EINVAL;

	if (!sm_supported(iommu))
		return -EINVAL;

	ret = pasid_dir_size(data->max_pasid, &size);
	if (ret)
		return ret;

	pasid_table_pa = pkvm_host_gpa_to_phys(data->pasid_table_gpa);
	if (!pasid_table_pa || !PAGE_ALIGNED(pasid_table_pa))
		return -EINVAL;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;
	info.ats_qdep = data->ats_qdep;
	info.ats_supported = data->ats_supported;
	info.ats_enabled = info.ats_supported;
	info.pasid_supported = data->pasid_supported;
	info.pasid_enabled = data->pasid_enabled;
	info.pri_supported = data->pri_supported;
	info.pri_enabled = data->pri_enabled;
	table.table = __pkvm_va(pasid_table_pa);
	table.max_pasid = data->max_pasid;
	info.pasid_table = &table;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		return ret;

	ret = pkvm_host_donate_hyp_share_ro(pasid_table_pa, size, true);
	if (ret) {
		pkvm_err("failed to write protect pasid dir for dev[%x:%x](err=%d)\n",
			 data->bus, data->devfn, ret);
		return ret;
	}

	__iommu_flush_cache(iommu, table.table, size);

	pkvm_dbg("%s: dev[%x:%x], ats_qdep: %d, pasid_table_gpa: %llx\n", __func__,
		 data->bus, data->devfn, info.ats_qdep, data->pasid_table_gpa);
	ret = device_pasid_table_setup(&info, data->bus, data->devfn);

	if (ret) {
		pkvm_hyp_donate_host(pasid_table_pa, size, false);
		/*
		 * If entry already exists, the host expects
		 * the hypercall to succeed.
		 */
		if (ret == -EEXIST)
			ret = 0;
	}
	return ret;
}

int pkvm_iommu_set_sm_ce(struct set_sm_ce_data *in, struct set_sm_ce_data *out)
{
	int ret = iommu_set_sm_ce(in);

	*out = *in;
	return ret;
}

static int iommu_pasid_setup_fl(struct pasid_setup_fl_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };
	struct dmar_domain *domain;
	phys_addr_t fsptptr;
	int flags = 0, level, ret;
	u16 did = 0;

	if (!iommu || !iommu->root_entry)
		return -EINVAL;

	if (!sm_supported(iommu))
		return -EINVAL;

	if (!data->fsptptr_gpa) {
		pkvm_err("%s: First-level setup not allowed for passthrough\n", __func__);
		return -EPERM;
	}

	if (data->force_snoop && !ecap_sc_support(iommu->ecap)) {
		pkvm_err("%s: iommu%d does not support snoop control\n",
			 __func__, iommu->seq_id);
		return -EINVAL;
	}

	fsptptr = pkvm_host_gpa_to_phys(data->fsptptr_gpa);
	if (!fsptptr || !PAGE_ALIGNED(fsptptr))
		return -EINVAL;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		return ret;

	domain = pkvm_get_iommu_domain(fsptptr, iommu, &did);
	if (!domain) {
		pkvm_err("%s: Failed to locate domain with pgd_gpa: %llx\n",
			 __func__, data->fsptptr_gpa);
		return -EINVAL;
	}

	ret = -EINVAL;
	if (!domain->use_first_level) {
		pkvm_err("%s: Domain[pgd:%llx] does not use first-level translation\n",
			 __func__, domain->root_pa);
		goto put_domain;
	}

	level = agaw_to_level(domain->agaw);
	if (level != 4 && level != 5) {
		pkvm_err("%s: Domain has invalid level %d\n",
			 __func__, level);
		goto put_domain;
	}

	pkvm_dbg("%s: dev[%x:%x], pasid: %x, fsptptr_gpa: %llx, did: %d\n", __func__,
		 data->bus, data->devfn, data->pasid, data->fsptptr_gpa, did);

	if (data->force_snoop)
		flags |= PASID_FLAG_PAGE_SNOOP;
	if (level == 5)
		flags |= PASID_FLAG_FL5LP;
	/* Scalable mode is required above, so SMPWC decides walk snooping. */
	if (ecap_smpwc(iommu->ecap))
		flags |= PASID_FLAG_PWSNP;
	ret = intel_pasid_setup_first_level(iommu, &info, domain, fsptptr,
					    data->pasid, did, flags);

put_domain:
	if (ret)
		pkvm_put_iommu_domain(domain, iommu);

	return ret;
}

int pkvm_iommu_pasid_setup_fl(struct pasid_setup_fl_data *in, struct pasid_setup_fl_data *out)
{
	int ret = iommu_pasid_setup_fl(in);

	*out = *in;
	return ret;
}

static int iommu_pasid_setup_sl(struct pasid_setup_sl_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };
	struct dmar_domain *domain;
	phys_addr_t root;
	u16 did = 0;
	int ret;

	if (!iommu || !iommu->root_entry)
		return -EINVAL;

	if (!sm_supported(iommu))
		return -EINVAL;

	ret = domain_root_from_gpa(data->root_gpa, &root);
	if (ret)
		return ret;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		return ret;

	domain = pkvm_get_iommu_domain(root, iommu, &did);
	if (!domain) {
		pkvm_err("%s: Failed to locate domain with root_gpa: %llx\n",
			 __func__, data->root_gpa);
		return -EINVAL;
	}
	if (domain->use_first_level) {
		pkvm_err("%s: Domain has use_first_level set, expected SL\n", __func__);
		pkvm_put_iommu_domain(domain, iommu);
		return -EINVAL;
	}

	pkvm_dbg("%s: dev[%x:%x], pasid: %x, root_gpa: %llx, did: %d\n", __func__,
		 data->bus, data->devfn, data->pasid, data->root_gpa, did);

	ret = intel_pasid_setup_second_level(iommu, domain, &info, did,
					     data->pasid);
	if (ret)
		pkvm_put_iommu_domain(domain, iommu);

	return ret;
}

int pkvm_iommu_pasid_setup_sl(struct pasid_setup_sl_data *in, struct pasid_setup_sl_data *out)
{
	int ret = iommu_pasid_setup_sl(in);

	*out = *in;
	return ret;
}

int pkvm_iommu_pasid_teardown(struct pasid_teardown_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct dmar_domain *domain;
	struct pkvm_device *device;
	struct pasid_table *table;
	int ret;

	if (!iommu || !iommu->root_entry)
		return -EINVAL;

	if (!sm_supported(iommu))
		return -EINVAL;

	pkvm_spin_lock(&iommu->lock);
	device = pkvm_get_iommu_device(iommu, data->segment,
				       data->bus, data->devfn);
	if (IS_ERR(device)) {
		ret = PTR_ERR(device);
		goto out_unlock;
	}

	table = device->info.pasid_table;
	if (!table || data->pasid >= table->max_pasid) {
		ret = -EINVAL;
		goto out_unlock;
	}

	pkvm_dbg("%s: dev[%x:%x], pasid: %x\n", __func__,
		 data->bus, data->devfn, data->pasid);
	/* Keep the device alive until all PASID invalidations complete. */
	ret = intel_pasid_tear_down_entry(iommu, device, data->pasid, false,
					  &domain);
	if (!ret && domain)
		pkvm_put_iommu_domain(domain, iommu);

out_unlock:
	pkvm_spin_unlock(&iommu->lock);
	return ret;
}

int pkvm_iommu_alloc_domain(u64 iommu_phys, u64 root_gpa, u8 agaw,
			    bool use_first_level)
{
	phys_addr_t root = pkvm_host_gpa_to_phys(root_gpa);
	struct intel_iommu *iommu = iommu_from_phys(iommu_phys);
	struct dmar_domain *domain;
	int ret;

	if (!iommu)
		return -EINVAL;

	ret = pkvm_host_donate_hyp_share_ro(root, VTD_PAGE_SIZE, true);
	if (ret)
		return ret;

	domain = pkvm_alloc_iommu_domain(iommu, root, agaw, use_first_level);
	if (IS_ERR(domain)) {
		pkvm_hyp_donate_host(root, VTD_PAGE_SIZE, false);
		return PTR_ERR(domain);
	}

	return 0;
}

int pkvm_iommu_free_domain(u64 root_gpa, struct pkvm_memcache *mc)
{
	phys_addr_t root = pkvm_host_gpa_to_phys(root_gpa);

	memset(mc, 0, sizeof(*mc));
	return pkvm_free_iommu_domain(root, mc);
}

static int iommu_domain_map(struct iommu_domain_map_data *data)
{
	phys_addr_t root = pkvm_host_gpa_to_phys(data->root_gpa);
	struct dmar_domain *domain;
	int ret;

	if (!root || !PAGE_ALIGNED(root))
		return -EINVAL;

	domain = pkvm_get_iommu_domain_by_root(root);
	if (!domain)
		return -EINVAL;

	pkvm_spin_lock(&domain->lock);
	ret = pkvm_iommu_pgtable_map(domain, data->iova, data->phys,
				     data->size, data->prot,
				     &data->mc);
	pkvm_spin_unlock(&domain->lock);
	__pkvm_put_iommu_domain(domain);

	return ret;
}

int pkvm_iommu_domain_map(struct iommu_domain_map_data *in,
			  struct iommu_domain_map_data *out)
{
	int ret = iommu_domain_map(in);

	*out = *in;
	return ret;
}

int pkvm_iommu_domain_unmap(u64 root_gpa, unsigned long iova, size_t size,
			    bool sync)
{
	phys_addr_t root = pkvm_host_gpa_to_phys(root_gpa);
	struct dmar_domain *domain;
	int ret;

	if (!root || !PAGE_ALIGNED(root))
		return -EINVAL;

	domain = pkvm_get_iommu_domain_by_root(root);
	if (!domain)
		return -EINVAL;

	pkvm_spin_lock(&domain->lock);
	ret = pkvm_iommu_pgtable_unmap(domain, iova, size);
	if (!ret && sync)
		ret = pkvm_iommu_pgtable_sync(domain, iova, size);
	pkvm_spin_unlock(&domain->lock);
	__pkvm_put_iommu_domain(domain);

	return ret;
}

int pkvm_iommu_domain_sync(u64 root_gpa, unsigned long iova, size_t size)
{
	phys_addr_t root = pkvm_host_gpa_to_phys(root_gpa);
	struct dmar_domain *domain;
	unsigned long end;
	int ret = 0;

	if (!root || !PAGE_ALIGNED(root))
		return -EINVAL;

	domain = pkvm_get_iommu_domain_by_root(root);
	if (!domain)
		return -EINVAL;

	pkvm_spin_lock(&domain->lock);
	if (!size || !PAGE_ALIGNED(iova) || !PAGE_ALIGNED(size) ||
	    check_add_overflow(iova, size, &end) ||
	    end > BIT_ULL(domain->iova_bits)) {
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = pkvm_iommu_pgtable_sync(domain, iova, size);
out_unlock:
	pkvm_spin_unlock(&domain->lock);
	__pkvm_put_iommu_domain(domain);

	return ret;
}

int pkvm_iommu_modify_irte(struct modify_irte_data *data)
{
	struct irte modified = { .low = data->irte_lo, .high = data->irte_hi };
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	unsigned long unpin_pda_pa = -1UL;
	struct irte *irte;
	int ret = 0;

	if (!iommu)
		return -EINVAL;

	if (data->index >= SZ_1M / sizeof(struct irte)) {
		pkvm_err("iommu%d: modify_irte: index %u out of range\n",
			 iommu->seq_id, data->index);
		return -EINVAL;
	}

	if (modified.pst == 1) {
		/* Posted Mode RsvdZ Bits: 2-7, 12-13, 24-37, 84-95 */
		if (modified.p_res0 || modified.p_res1 ||
		    modified.p_res2 || modified.p_res3)
			return -EINVAL;
	} else {
		/* Remapping mode RsvdZ Bits: 12-14, 24-31, 84-127 */
		if (modified.__res1 || modified.r_res1 ||
		    modified.__res3)
			return -EINVAL;
	}

	pkvm_spin_lock(&iommu->lock);

	if (!iommu->ir_table) {
		pkvm_err("iommu%d: modify_irte: IR table not set up\n", iommu->seq_id);
		ret = -EINVAL;
		goto unlock;
	}

	/*
	 * If the new IRTE is in posted mode, pin the PDA page before writing
	 * the IRTE to prevent the host from donating it to a guest after the
	 * IRTE is in place.
	 */
	if (modified.pst == 1) {
		unsigned long pda_pa = ((u64)modified.pda_h << 32) | ((u64)modified.pda_l << 6);

		ret = pkvm_host_use_dma(PAGE_ALIGN_DOWN(pda_pa), PAGE_SIZE);
		if (ret) {
			pkvm_err("iommu%d: modify_irte: index[%u] pinning PDA[%lx] failed(err=%d)\n",
				 iommu->seq_id, data->index, pda_pa, ret);
			goto unlock;
		}
	}

	/*
	 * If the existing IRTE was in posted mode, get the old PDA to
	 * unpin after successful update and cache invalidation.
	 */
	irte = &iommu->ir_table[data->index];
	if (irte->pst == 1)
		unpin_pda_pa = ((u64)irte->pda_h << 32) | ((u64)irte->pda_l << 6);

	if ((irte->pst == 1) || (modified.pst == 1)) {
		u128 old = irte->irte;

		/*
		 * The 128-bit IRTE must be updated atomically, as hardware reads
		 * it concurrently. We hold iommu->lock and IRTEs are only written
		 * by software, so the compare can never fail; a failure would mean
		 * a locking/invariant bug, so treat it as fatal.
		 */
		BUG_ON(!try_cmpxchg128(&irte->irte, &old, modified.irte));
	} else {
		WRITE_ONCE(irte->low, modified.low);
		WRITE_ONCE(irte->high, modified.high);
	}

	__iommu_flush_cache(iommu, irte, sizeof(*irte));

unlock:
	pkvm_spin_unlock(&iommu->lock);

	if (!ret)
		ret = qi_flush_iec(iommu, data->index, 0);

	/*
	 * Only release the old PDA once both the IRTE update and the IEC flush
	 * have succeeded. If the flush failed the IOMMU may still hold a cached
	 * IRTE referencing this page; unpinning it would let the host reclaim
	 * and donate it to a guest/pKVM while the IOMMU can still post interrupts
	 * into it, corrupting protected memory. Keeping it pinned on failure is
	 * leak-safe.
	 */
	if (!ret && unpin_pda_pa != -1UL)
		pkvm_host_unuse_dma(PAGE_ALIGN_DOWN(unpin_pda_pa), PAGE_SIZE);

	return ret;
}
