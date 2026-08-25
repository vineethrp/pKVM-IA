// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2026 Google.
 *
 */
#include <asm/kvm_pkvm.h>
#include <linux/dmar.h>
#include <linux/pci.h>
#include "pkvm/mmu.h"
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
	int ret;

	memset(mc, 0, sizeof(*mc));
	ret = pkvm_free_iommu_domain(root, mc);

	return ret;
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

int pkvm_iommu_clear_ce(struct clear_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = {};
	struct dmar_domain *domain;
	int ret;

	if (!iommu)
		return -EINVAL;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;

	ret = domain_context_clear_one(&info, data->bus, data->devfn,
				       &domain);
	if (!ret && domain)
		pkvm_put_iommu_domain(domain, iommu);

	return ret;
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

static int accept_page_donation(struct intel_iommu *iommu,
				u64 *donation_page_gpa)
{
	phys_addr_t donation_page;
	int ret = 0;

	pkvm_spin_lock(&iommu->lock);
	if (!*donation_page_gpa || iommu->donation_page)
		goto out_unlock;

	donation_page = pkvm_host_gpa_to_phys(*donation_page_gpa);
	ret = pkvm_host_donate_hyp_share_ro(donation_page, VTD_PAGE_SIZE,
					    true);
	if (ret) {
		pkvm_err("iommu%d: failed to accept donated page: %d\n",
			 iommu->seq_id, ret);
		goto out_unlock;
	}

	iommu->donation_page = __pkvm_va(donation_page);
	*donation_page_gpa = 0;

out_unlock:
	pkvm_spin_unlock(&iommu->lock);
	return ret;
}

static int iommu_set_lm_ce(struct set_lm_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = {};
	struct dmar_domain *domain;
	phys_addr_t root;
	u16 did;
	int ret;

	if (!iommu || !iommu->root_entry || sm_supported(iommu))
		return -EINVAL;

	ret = domain_root_from_gpa(data->root_gpa, &root);
	if (ret)
		return ret;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.ats_qdep = data->ats_qdep;
	info.ats_supported = data->ats_supported;
	/*
	 * The host sets up the context before it enables ATS on the device,
	 * so its ats_enabled state cannot tell whether a device-TLB cache tag
	 * is needed. ATS is only allowed for SATC devices and the host is
	 * expected to enable it for all of them, so track ats_supported.
	 */
	info.ats_enabled = info.ats_supported;
	info.iommu = iommu;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		return ret;

	domain = pkvm_get_iommu_domain(root, iommu, &did);
	if (!domain)
		return -EINVAL;

	ret = domain_context_mapping_one(domain, &info, did);
	if (!ret)
		return 0;

	pkvm_put_iommu_domain(domain, iommu);
	if (ret == -EEXIST)
		ret = 0;

	return ret;
}

int pkvm_iommu_set_lm_ce(struct set_lm_ce_data *in,
			 struct set_lm_ce_data *out)
{
	int ret = iommu_set_lm_ce(in);

	*out = *in;
	return ret;
}

static int pasid_dir_size(u32 max_pasid, unsigned long *size)
{
	if (max_pasid < PASID_TBL_ENTRIES * 512 ||
	    max_pasid > PASID_MAX || !is_power_of_2(max_pasid))
		return -EINVAL;

	*size = max_pasid >> (PASID_PDE_SHIFT - 3);
	return 0;
}

static int iommu_set_sm_ce(struct set_sm_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = {};
	struct pasid_table table = {};
	phys_addr_t pasid_table_pa;
	unsigned long size;
	int ret;

	if (!iommu || !iommu->root_entry || !sm_supported(iommu))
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
	info.ats_qdep = data->ats_qdep;
	info.ats_supported = data->ats_supported;
	info.ats_enabled = info.ats_supported;
	info.pasid_supported = data->pasid_supported;
	info.pasid_enabled = data->pasid_enabled;
	info.pri_supported = data->pri_supported;
	info.pri_enabled = data->pri_enabled;
	info.iommu = iommu;
	table.table = __pkvm_va(pasid_table_pa);
	table.max_pasid = data->max_pasid;
	info.pasid_table = &table;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		return ret;

	ret = pkvm_host_donate_hyp_share_ro(pasid_table_pa, size, true);
	if (ret)
		return ret;

	__iommu_flush_cache(iommu, table.table, size);
	ret = device_pasid_table_setup(&info, data->bus, data->devfn);
	if (ret) {
		pkvm_hyp_donate_host(pasid_table_pa, size, false);
		if (ret == -EEXIST)
			ret = 0;
	}

	return ret;
}

int pkvm_iommu_set_sm_ce(struct set_sm_ce_data *in,
			 struct set_sm_ce_data *out)
{
	int ret = iommu_set_sm_ce(in);

	*out = *in;
	return ret;
}

static int iommu_pasid_setup_fl(struct pasid_setup_fl_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = {};
	struct dmar_domain *domain;
	phys_addr_t fsptptr;
	int flags = 0, level, ret;
	u16 did;

	if (!iommu || !iommu->root_entry || !sm_supported(iommu))
		return -EINVAL;

	/* First-level setup is not allowed for passthrough. */
	if (!data->fsptptr_gpa)
		return -EPERM;

	/* PGSNP is reserved when the IOMMU has no snoop control. */
	if (data->force_snoop && !ecap_sc_support(iommu->ecap))
		return -EINVAL;

	fsptptr = pkvm_host_gpa_to_phys(data->fsptptr_gpa);
	if (!fsptptr || !PAGE_ALIGNED(fsptptr))
		return -EINVAL;

	domain = pkvm_get_iommu_domain(fsptptr, iommu, &did);
	if (!domain)
		return -EINVAL;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;

	/*
	 * The walk depth must come from the domain the hypervisor validated,
	 * never from the host: a mismatch makes the IOMMU read a page at the
	 * wrong level as a page table.
	 */
	ret = -EINVAL;
	if (!domain->use_first_level)
		goto out_put_domain;

	level = agaw_to_level(domain->agaw);
	if (level != 4 && level != 5)
		goto out_put_domain;

	if (level == 5)
		flags |= PASID_FLAG_FL5LP;
	if (data->force_snoop)
		flags |= PASID_FLAG_PAGE_SNOOP;
	/* Scalable mode is required above, so SMPWC decides walk snooping. */
	if (ecap_smpwc(iommu->ecap))
		flags |= PASID_FLAG_PWSNP;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		goto out_put_domain;

	ret = intel_pasid_setup_first_level(iommu, &info, domain, fsptptr,
					    data->pasid, did, flags);
	if (!ret)
		return 0;

out_put_domain:
	pkvm_put_iommu_domain(domain, iommu);
	return ret;
}

int pkvm_iommu_pasid_setup_fl(struct pasid_setup_fl_data *in,
			      struct pasid_setup_fl_data *out)
{
	int ret = iommu_pasid_setup_fl(in);

	*out = *in;
	return ret;
}

static int iommu_pasid_setup_sl(struct pasid_setup_sl_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = {};
	struct dmar_domain *domain;
	phys_addr_t root;
	u16 did;
	int ret;

	if (!iommu || !iommu->root_entry || !sm_supported(iommu))
		return -EINVAL;

	ret = domain_root_from_gpa(data->root_gpa, &root);
	if (ret)
		return ret;

	domain = pkvm_get_iommu_domain(root, iommu, &did);
	if (!domain)
		return -EINVAL;

	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;
	info.iommu = iommu;

	ret = accept_page_donation(iommu, &data->donation_page_gpa);
	if (ret)
		goto out_put_domain;

	ret = intel_pasid_setup_second_level(iommu, domain, &info,
					     did, data->pasid);
	if (!ret)
		return 0;

out_put_domain:
	pkvm_put_iommu_domain(domain, iommu);
	return ret;
}

int pkvm_iommu_pasid_setup_sl(struct pasid_setup_sl_data *in,
			      struct pasid_setup_sl_data *out)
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

	if (!iommu || !iommu->root_entry || !sm_supported(iommu))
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

	/* Keep the device alive until all PASID invalidations complete. */
	ret = intel_pasid_tear_down_entry(iommu, device, data->pasid, false,
					  &domain);
	if (!ret && domain)
		pkvm_put_iommu_domain(domain, iommu);

out_unlock:
	pkvm_spin_unlock(&iommu->lock);
	return ret;
}

int pkvm_iommu_modify_irte(struct modify_irte_data *data)
{
	struct irte modified = {
		.low = data->irte_lo,
		.high = data->irte_hi,
	};
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	unsigned long new_pda = ULONG_MAX;
	unsigned long old_pda = ULONG_MAX;
	bool irte_updated = false;
	struct irte *irte;
	int ret = 0;

	if (!iommu)
		return -EINVAL;

	if (data->index >= SZ_1M / sizeof(*irte)) {
		pkvm_err("iommu%d: IRTE index %u out of range\n",
			 iommu->seq_id, data->index);
		return -EINVAL;
	}

	if (modified.pst) {
		/* Posted-mode reserved-zero bits: 2-7, 12-13, 24-37, 84-95. */
		if (modified.p_res0 || modified.p_res1 ||
		    modified.p_res2 || modified.p_res3)
			return -EINVAL;
	} else {
		/* Remapped-mode reserved-zero bits: 12-14, 24-31, 84-127. */
		if (modified.__res1 || modified.r_res1 || modified.__res3)
			return -EINVAL;
	}

	pkvm_spin_lock(&iommu->lock);
	if (!iommu->ir_table) {
		pkvm_err("iommu%d: interrupt-remapping table is not set up\n",
			 iommu->seq_id);
		ret = -EINVAL;
		goto out_unlock;
	}

	/* Pin the new posted-interrupt descriptor before publishing its PDA. */
	if (modified.pst) {
		new_pda = ((u64)modified.pda_h << 32) |
			  ((u64)modified.pda_l << 6);

		ret = pkvm_host_use_dma(PAGE_ALIGN_DOWN(new_pda), PAGE_SIZE);
		if (ret) {
			pkvm_err("iommu%d: failed to pin IRTE%u PDA %#lx: %d\n",
				 iommu->seq_id, data->index, new_pda, ret);
			goto out_unlock;
		}
	}

	irte = &iommu->ir_table[data->index];
	if (irte->pst)
		old_pda = ((u64)irte->pda_h << 32) | ((u64)irte->pda_l << 6);

	if (irte->pst || modified.pst) {
		u128 old = irte->irte;

		/*
		 * Hardware may read an IRTE concurrently, so any transition to or
		 * from posted mode must update all 128 bits atomically. Software is
		 * the only writer and iommu->lock serializes it, so a failure means
		 * an invariant was violated. Keep the old entry intact and fail the
		 * hypercall instead of crashing pKVM.
		 */
		if (!try_cmpxchg128(&irte->irte, &old, modified.irte)) {
			pkvm_err("iommu%d: concurrent update of IRTE%u\n",
				 iommu->seq_id, data->index);
			ret = -EAGAIN;
			goto out_unlock;
		}
	} else {
		WRITE_ONCE(irte->low, modified.low);
		WRITE_ONCE(irte->high, modified.high);
	}
	irte_updated = true;

	__iommu_flush_cache(iommu, irte, sizeof(*irte));

out_unlock:
	pkvm_spin_unlock(&iommu->lock);
	if (!ret)
		ret = qi_flush_iec(iommu, data->index, 0);

	/* A failed publication never exposed the new descriptor to hardware. */
	if (ret && !irte_updated && new_pda != ULONG_MAX)
		pkvm_host_unuse_dma(PAGE_ALIGN_DOWN(new_pda), PAGE_SIZE);

	/*
	 * Release the old descriptor only after the IEC flush succeeds. If it
	 * fails, the IOMMU may retain a cached reference, so leaking the pin is
	 * safer than allowing the host to reclaim or donate the page.
	 */
	if (!ret && old_pda != ULONG_MAX)
		pkvm_host_unuse_dma(PAGE_ALIGN_DOWN(old_pda), PAGE_SIZE);

	return ret;
}
