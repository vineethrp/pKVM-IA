// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2026 Google.
 */

#define pr_fmt(fmt)     "DMAR: pkvm: " fmt

#include <linux/kernel.h>
#include <linux/module.h>
#include "iommu.h"
#include "pasid.h"
#include "../iommu-pages.h"

u64 pkvm_readq(struct intel_iommu *iommu, unsigned long offset)
{
	union pkvm_hc_data d = { 0 };
	int ret;

	ret = pkvm_hypercall_out(iommu_mmio_read, &d, iommu->reg_phys + offset, sizeof(u64));
	if (ret)
		pr_err("%s: iommu_mmio_read(reg_phys: %llx, off: %lx) failed(err=%d)\n",
		       __func__, iommu->reg_phys, offset, ret);

	return d.iommu_mmio_read.val;
}

u32 pkvm_readl(struct intel_iommu *iommu, unsigned long offset)
{
	union pkvm_hc_data d = { 0 };
	int ret;

	ret = pkvm_hypercall_out(iommu_mmio_read, &d, iommu->reg_phys + offset, sizeof(u32));
	if (ret)
		pr_err("%s: iommu_mmio_read(reg_phys: %llx, off: %lx) failed(err=%d)\n",
		       __func__, iommu->reg_phys, offset, ret);

	return (u32)d.iommu_mmio_read.val;
}

void pkvm_writeq(struct intel_iommu *iommu, unsigned long offset, u64 val)
{
	int ret;

	ret = pkvm_hypercall(iommu_mmio_write, iommu->reg_phys + offset, sizeof(u64), val);
	if (ret)
		pr_err("%s: iommu_mmio_write(phys: %llx, off: %lx, val: %llx) failed(err=%d)\n",
		       __func__, iommu->reg_phys, offset, val, ret);
}

void pkvm_writel(struct intel_iommu *iommu, unsigned long offset, u32 val)
{
	int ret;

	ret = pkvm_hypercall(iommu_mmio_write, iommu->reg_phys + offset, sizeof(u32), val);
	if (ret)
		pr_err("%s: iommu_mmio_write(phys: %llx, off: %lx, val: %x) failed(err=%d)\n",
		       __func__, iommu->reg_phys, offset, val, ret);
}

static struct intel_iommu_info infos[PKVM_MAX_IOMMU_NUM] __initdata;

int __init pkvm_host_prepare_iommu(void)
{
	struct pkvm_iommu_device_id satc_devs[PKVM_MAX_SATC_DEVS];
	struct dmar_drhd_unit *drhd;
	struct intel_iommu *iommu;
	unsigned int nr_satc_devs;
	unsigned int nr_iommus = 0;
	int ret;

	down_write(&dmar_global_lock);
	ret = dmar_table_init();
	if (ret) {
		pr_err("Failed to initialize DMAR table!\n");
		goto out;
	}

	ret = dmar_dev_scope_init();
	if (ret) {
		pr_err("Failed to initialize DMAR device scopes: %d\n", ret);
		goto out;
	}

	ret = -ENODEV;
	for_each_iommu(iommu, drhd) {
		struct intel_iommu_info *info;

		if (nr_iommus == ARRAY_SIZE(infos)) {
			pr_warn("More than %zu IOMMUs are not supported\n",
				ARRAY_SIZE(infos));
			ret = -E2BIG;
			goto out;
		}

		if (drhd->ignored) {
			pr_warn("iommu%d ignored, but pKVM needs iommu to be enabled!\n",
				iommu->seq_id);
			ret = -EOPNOTSUPP;
			goto out;
		}

		if (readl(iommu->reg + DMAR_GSTS_REG) & DMA_GSTS_TES) {
			pr_warn("iommu%d: Translation enabled before initialization!\n",
					iommu->seq_id);
			ret = -EBUSY;
			goto out;
		}

		/*
		 * Since pKVM is not expected to be supported on ancient hardware which
		 * requires write buffer flushing, require cap_rwbf=0 for simplicity.
		 */
		if (cap_rwbf(iommu->cap)) {
			pr_warn("iommu%d: CAP.RWBF=1 is not supported!\n", iommu->seq_id);
			ret = -EOPNOTSUPP;
			goto out;
		}

		/* pKVM expects Queued Invalidation support for simplicity and efficiency */
		if (!ecap_qis(iommu->ecap)) {
			pr_warn("iommu%d: Queued Invalidation not supported!\n", iommu->seq_id);
			ret = -EOPNOTSUPP;
			goto out;
		}

		/* pKVM requires x2APIC and expects EIM and IR support */
		if (!ecap_eim_support(iommu->ecap)) {
			pr_warn("iommu%d: Extended Interrupt mode not supported!\n", iommu->seq_id);
			ret = -EOPNOTSUPP;
			goto out;
		}
		if (!ecap_ir_support(iommu->ecap)) {
			pr_warn("iommu%d: Interrupt Remapping not supported!\n", iommu->seq_id);
			ret = -EOPNOTSUPP;
			goto out;
		}

		info = &infos[nr_iommus++];
		info->reg_phys = iommu->reg_phys;
		info->reg_size = iommu->reg_size;
		info->cap = iommu->cap;
		info->ecap = iommu->ecap;
		info->segment = iommu->segment;
		info->scalable_mode = sm_supported(iommu);
		info->superpage_enabled = intel_iommu_superpage_enabled();
		info->seq_id = iommu->seq_id;
		info->agaw = iommu->agaw;
		info->msagaw = iommu->msagaw;
	}

	if (!nr_iommus)
		goto out;

	ret = pkvm_scan_satc_devs(satc_devs, &nr_satc_devs,
				  ARRAY_SIZE(satc_devs));
	if (ret)
		goto out;

	ret = pkvm_sym(pkvm_prepare_iommus)(infos, nr_iommus,
					    satc_devs, nr_satc_devs);
out:
	up_write(&dmar_global_lock);
	return ret;
}

int __init pkvm_host_init_iommu(void)
{
	int ret = intel_iommu_init();

	if (!ret)
		pr_info("IOMMU initialized!\n");
	else
		pr_err("IOMMU initialization failed(err=%d)\n", ret);

	return ret;
}

int pkvm_iec_flush(struct intel_iommu *iommu, bool global, int index, int mask)
{
	return pkvm_hypercall(iommu_iec_flush, iommu->reg_phys, index, mask, global);
}

int pkvm_context_clear(struct intel_iommu *iommu, u8 bus, u8 devfn)
{
	union pkvm_hc_data d = { 0 };
	struct clear_ce_data *data = &d.iommu_clear_ce.data;

	data->phys = iommu->reg_phys;
	data->segment = iommu->segment;
	data->bus = bus;
	data->devfn = devfn;

	return pkvm_hypercall_in(iommu_clear_ce, &d);
}

int pkvm_context_mapping(struct intel_iommu *iommu, struct device_domain_info *info,
			 u8 bus, u8 devfn, u64 root_gpa)
{
	union pkvm_hc_data d = { 0 };
	struct set_lm_ce_data *data = &d.iommu_set_lm_ce.in;
	int ret;

	data->phys = iommu->reg_phys;
	data->root_gpa = root_gpa;
	data->segment = iommu->segment;
	data->bus = bus;
	data->devfn = devfn;
	data->ats_qdep = info ? info->ats_qdep : 0;
	data->ats_supported = info ? info->ats_supported : 0;

	spin_lock(&iommu->lock);
	ret = pkvm_hypercall_inout(iommu_set_lm_ce, &d, &d);
	if (ret == -ENOMEM) {
		void *donation_page = iommu_alloc_pages_node_sz(iommu->node, GFP_ATOMIC, SZ_4K);

		if (!donation_page) {
			pr_err("iommu%d: failed to allocate context page\n", iommu->seq_id);
			spin_unlock(&iommu->lock);
			return -ENOMEM;
		}
		data->donation_page_gpa = virt_to_phys(donation_page);
		ret = pkvm_hypercall_inout(iommu_set_lm_ce, &d, &d);

		/*
		 * If the hypervisor used donation_gpa, it will be set to 0.
		 * Free the page if hypervisor didn't use the page.
		 */
		if (data->donation_page_gpa)
			iommu_free_pages(phys_to_virt(data->donation_page_gpa));
	}
	spin_unlock(&iommu->lock);

	return ret;
}

int pkvm_pasid_table_setup(struct intel_iommu *iommu, struct device_domain_info *info,
			   u8 bus, u8 devfn)
{
	union pkvm_hc_data d = { 0 };
	struct set_sm_ce_data *data = &d.iommu_set_sm_ce.in;
	int ret;

	data->phys = iommu->reg_phys;
	data->pasid_table_gpa = virt_to_phys(info->pasid_table->table);
	data->max_pasid = info->pasid_table->max_pasid;
	data->segment = iommu->segment;
	data->bus = bus;
	data->devfn = devfn;
	data->pasid_supported = info->pasid_supported;
	data->pasid_enabled = info->pasid_enabled;
	data->ats_supported = info->ats_supported;
	data->ats_qdep = info->ats_qdep;
	data->pri_supported = info->pri_supported;
	data->pri_enabled = info->pri_enabled;

	spin_lock(&iommu->lock);
	ret = pkvm_hypercall_inout(iommu_set_sm_ce, &d, &d);
	if (ret == -ENOMEM) {
		void *donation_page = iommu_alloc_pages_node_sz(iommu->node,
								GFP_ATOMIC, SZ_4K);

		if (!donation_page) {
			pr_err("iommu%d: failed to allocate context page\n", iommu->seq_id);
			spin_unlock(&iommu->lock);
			return -ENOMEM;
		}
		data->donation_page_gpa = virt_to_phys(donation_page);
		ret = pkvm_hypercall_inout(iommu_set_sm_ce, &d, &d);

		if (data->donation_page_gpa)
			iommu_free_pages(phys_to_virt(data->donation_page_gpa));
	}
	spin_unlock(&iommu->lock);

	return ret;
}

int pkvm_pasid_setup_fl(struct device_domain_info *info, phys_addr_t fsptptr,
			u32 pasid, int flags)
{
	union pkvm_hc_data d = { 0 };
	struct pasid_setup_fl_data *data = &d.iommu_pasid_setup_fl.in;
	struct intel_iommu *iommu = info->iommu;
	int ret;

	data->phys = iommu->reg_phys;
	data->fsptptr_gpa = fsptptr;
	data->pasid = pasid;
	data->force_snoop = !!(flags & PASID_FLAG_PAGE_SNOOP);
	data->segment = info->segment;
	data->bus = info->bus;
	data->devfn = info->devfn;

	spin_lock(&iommu->lock);
	ret = pkvm_hypercall_inout(iommu_pasid_setup_fl, &d, &d);
	if (ret == -ENOMEM) {
		void *donation_page = iommu_alloc_pages_node_sz(iommu->node, GFP_ATOMIC, SZ_4K);

		if (!donation_page) {
			pr_err("iommu%d: failed to allocate pasid table page\n", iommu->seq_id);
			spin_unlock(&iommu->lock);
			return -ENOMEM;
		}
		data->donation_page_gpa = virt_to_phys(donation_page);
		ret = pkvm_hypercall_inout(iommu_pasid_setup_fl, &d, &d);

		if (data->donation_page_gpa)
			iommu_free_pages(phys_to_virt(data->donation_page_gpa));
	}
	spin_unlock(&iommu->lock);

	return ret;
}

int pkvm_pasid_setup_sl(struct device_domain_info *info, phys_addr_t ssptptr,
			u32 pasid)
{
	union pkvm_hc_data d = { 0 };
	struct pasid_setup_sl_data *data = &d.iommu_pasid_setup_sl.in;
	struct intel_iommu *iommu = info->iommu;
	int ret;

	data->phys = iommu->reg_phys;
	data->root_gpa = ssptptr;
	data->pasid = pasid;
	data->segment = info->segment;
	data->bus = info->bus;
	data->devfn = info->devfn;

	spin_lock(&iommu->lock);
	ret = pkvm_hypercall_inout(iommu_pasid_setup_sl, &d, &d);
	if (ret == -ENOMEM) {
		void *donation_page = iommu_alloc_pages_node_sz(iommu->node, GFP_ATOMIC, SZ_4K);

		if (!donation_page) {
			pr_err("iommu%d: failed to allocate pasid table page\n", iommu->seq_id);
			spin_unlock(&iommu->lock);
			return -ENOMEM;
		}
		data->donation_page_gpa = virt_to_phys(donation_page);
		ret = pkvm_hypercall_inout(iommu_pasid_setup_sl, &d, &d);

		if (data->donation_page_gpa)
			iommu_free_pages(phys_to_virt(data->donation_page_gpa));
	}
	spin_unlock(&iommu->lock);

	return ret;
}

int pkvm_pasid_teardown(struct device_domain_info *info, u32 pasid)
{
	union pkvm_hc_data d = { 0 };
	struct pasid_teardown_data *data = &d.iommu_pasid_teardown.data;
	struct intel_iommu *iommu = info->iommu;

	data->phys = iommu->reg_phys;
	data->pasid = pasid;
	data->segment = info->segment;
	data->bus = info->bus;
	data->devfn = info->devfn;

	return pkvm_hypercall_in(iommu_pasid_teardown, &d);
}

int pkvm_alloc_domain(struct intel_iommu *iommu, void *root, u8 agaw,
		      bool use_first_level)
{
	int ret;

	ret = pkvm_hypercall(iommu_alloc_domain, iommu->reg_phys,
			     virt_to_phys(root), agaw, use_first_level);
	if (ret)
		pr_err("%s: pkvm failed to alloc domain on iommu%d (err=%d)\n",
		       __func__, iommu->seq_id, ret);

	return ret;
}

static phys_addr_t host_pa(void *addr)
{
	return __pa(addr);
}

static void *host_va(phys_addr_t phys)
{
	return __va(phys);
}

struct mc_alloc_arg {
	int nid;
	gfp_t gfp;
};

static void *host_mc_alloc_page(void *alloc_arg)
{
	struct mc_alloc_arg *arg = (struct mc_alloc_arg *)alloc_arg;

	return iommu_alloc_pages_node_sz(arg->nid, arg->gfp, SZ_4K);
}

static void free_domain_memcache(struct pkvm_memcache *mc)
{
	while (mc->count)
		iommu_free_pages(pop_pkvm_memcache_page(mc, host_va));
}

int pkvm_free_domain(void *root)
{
	union pkvm_hc_data out;
	int ret;

	ret = pkvm_hypercall_out(iommu_free_domain, &out, virt_to_phys(root));
	if (!ret)
		free_domain_memcache(&out.iommu_free_domain.memcache);
	return ret;
}

int pkvm_domain_map(void *root, int nid, unsigned long iova,
		    phys_addr_t phys, size_t size, unsigned int prot,
		    gfp_t gfp)
{
	union pkvm_hc_data d = { 0 };
	struct iommu_domain_map_data *data = &d.iommu_domain_map.in;
	int ret;

	data->root_gpa = virt_to_phys(root);
	data->iova = iova;
	data->phys = phys;
	data->size = size;
	data->prot = prot;
	data->mc.flags = PKVM_MC_DONATE_SHARE_RO;

	ret = pkvm_hypercall_inout(iommu_domain_map, &d, &d);
	if (ret == -ENOMEM) {
		struct mc_alloc_arg arg = {
			.nid = nid,
			.gfp = gfp,
		};

		ret = topup_pkvm_memcache(&data->mc, __pkvm_pgtable_max_pages(size >> PAGE_SHIFT),
					  host_mc_alloc_page, host_pa, &arg);
		if (!ret)
			ret = pkvm_hypercall_inout(iommu_domain_map, &d, &d);
		else
			pr_err("%s: memcache topup failed(err=%d)\n", __func__, ret);
	}

	if (ret) {
		pr_err("%s: domain map[iova: %lx, phys: %pa, size: %zx] failed (err=%d)\n",
		       __func__, iova, &phys, size, ret);

		/*
		 * pKVM would not have drained the memcache on
		 * hypercall failure. Free it if not empty.
		 */
		free_domain_memcache(&data->mc);
	}

	return ret;
}

int pkvm_domain_unmap(void *root, unsigned long iova, size_t size, bool sync)
{
	int ret = pkvm_hypercall(iommu_domain_unmap, virt_to_phys(root),
				 iova, size, sync);

	if (ret)
		pr_err("%s: domain unmap[iova: %lx, size: %zx] failed (err=%d)\n",
		       __func__, iova, size, ret);
	return ret;
}

int pkvm_domain_sync(void *root, unsigned long iova, size_t size)
{
	u64 root_gpa = virt_to_phys(root);
	int ret;

	ret = pkvm_hypercall(iommu_domain_sync, root_gpa, iova, size);
	if (ret)
		pr_err("%s: domain[root_pa: %llx] sync[iova: %lx, size: %zx] failed (err=%d)\n",
		       __func__, root_gpa, iova, size, ret);
	return ret;
}

int pkvm_modify_irte(struct intel_iommu *iommu, int index, const struct irte *irte_modified)
{
	union pkvm_hc_data d = { 0 };
	struct modify_irte_data *data = &d.iommu_modify_irte.data;
	int ret;

	data->phys    = iommu->reg_phys;
	data->index   = index;
	data->irte_lo = irte_modified->low;
	data->irte_hi = irte_modified->high;

	ret = pkvm_hypercall_in(iommu_modify_irte, &d);
	if (ret)
		pr_err("iommu%d: modify_irte index=%d failed (err=%d)\n",
		       iommu->seq_id, index, ret);
	return ret;
}

int pkvm_write_iommu_msi(struct intel_iommu *iommu, u32 offset,
			 u32 data, u32 addr, u32 uaddr)
{
	int ret = pkvm_hypercall(iommu_msi_write, iommu->reg_phys, offset,
				 data, addr, uaddr);

	if (ret) {
		pr_err("iommu%d: DMAR MSI message write failed (err=%d)\n",
		       iommu->seq_id, ret);
	}
	return ret;
}
