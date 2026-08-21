// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright © 2026 Google.
 *
 */
#include <asm/kvm_pkvm.h>
#include <linux/pci.h>
#include "pkvm/mmu.h"
#include "pkvm/memory.h"
#include "pkvm/pkvm.h"
#include "pkvm/debug.h"
#include "../iommu.h"

int pkvm_iommu_qi_submit(u64 phys, u64 desc_gpa, u32 count, u32 options)
{
	struct intel_iommu *iommu = iommu_from_phys(phys);

	if (!iommu || !iommu->qi)
		return -EINVAL;

	/*
	 * This hypercall is temporary so don't bother to write protect
	 * desc_gpa (host to hyp donation). It will be removed in future
	 * patches being replaced by a dedicated hypercall specifically
	 * for submitting QI_IEC_TYPE.
	 */
	return qi_submit_sync(iommu, pkvm_host_gpa_to_virt(desc_gpa),
			      count, options);
}

int pkvm_iommu_clear_ce(struct clear_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };

	if (!iommu)
		return -EINVAL;

	info.iommu = iommu;
	info.segment = data->segment;
	info.bus = data->bus;
	info.devfn = data->devfn;

	pkvm_dbg("%s: dev[%x:%x]\n", __func__, data->bus, data->devfn);
	return domain_context_clear_one(&info, data->bus, data->devfn);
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

static int iommu_set_lm_ce(struct set_lm_ce_data *data)
{
	struct intel_iommu *iommu = iommu_from_phys(data->phys);
	struct device_domain_info info = { 0 };
	struct dmar_domain domain = { 0 };
	int ret;

	if (!iommu || !iommu->root_entry)
		return -EINVAL;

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

	domain.root_pa = pkvm_host_gpa_to_phys(data->root_gpa);
	domain.agaw = data->agaw;
	domain.use_first_level = false;

	pkvm_dbg("%s: dev[%x:%x], did: %d, pgd: %llx, agaw: %d\n", __func__,
		 data->bus, data->devfn, data->did, domain.root_pa, domain.agaw);
	ret = domain_context_mapping_one(&domain, &info, data->did);
	/*
	 * If entry already exists, the host expects
	 * the hypercall to succeed.
	 */
	if (ret == -EEXIST)
		ret = 0;

	return ret;
}

int pkvm_iommu_set_lm_ce(struct set_lm_ce_data *in, struct set_lm_ce_data *out)
{
	int ret = iommu_set_lm_ce(in);

	*out = *in;
	return ret;
}
