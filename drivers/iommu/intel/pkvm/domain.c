// SPDX-License-Identifier: GPL-2.0
/* Copyright(c) 2026 Google. */


#include <linux/hashtable.h>
#include <asm/pkvm_spinlock.h>
#include "pkvm.h"
#include "pkvm/debug.h"
#include "pkvm/memory.h"
#include "pkvm/vmx/ept.h"
#include "../iommu.h"

static DEFINE_HASHTABLE(iommu_domain_hasht, 8);
static DECLARE_BITMAP(iommu_domains_bitmap, PKVM_MAX_DOMAIN_NUM);
static struct dmar_domain iommu_domains[PKVM_MAX_DOMAIN_NUM];
static DEFINE_PKVM_SPINLOCK(iommu_domain_lock);

/*
 * Passthrough domain for implementing passthrough (identity) mode for the host,
 * signified by the default DID (FLPT_DEFAULT_DID). A real passthrough mode
 * (no translation) would allow devices to access all physical memory. So model
 * passthrough mode as a second-stage domain backed by the host EPT instead.
 */
static struct dmar_domain pt_domain;

int init_pt_domain(void)
{
	int level = pkvm_host_ept_level();

	if (level < 2 || level > 6)
		return -EINVAL;

	INIT_LIST_HEAD(&pt_domain.cache_tags);
	pkvm_spin_lock_init(&pt_domain.cache_lock);
	pt_domain.qi_batch = &pt_domain._qi_batch;
	pt_domain.root_pa = pkvm_host_ept_root();
	pt_domain.agaw = level - 2;
	pkvm_spin_lock_init(&pt_domain.lock);

	return 0;
}

void pkvm_iommu_pt_flush(unsigned long paddr, unsigned long size)
{
	if (pt_domain.qi_batch)
		cache_tag_flush_range(&pt_domain, paddr, paddr + size - 1, 0);
}

static struct dmar_domain *__pkvm_get_iommu_domain_locked(phys_addr_t root, bool inc_ref)
{
	struct dmar_domain *domain;

	hash_for_each_possible(iommu_domain_hasht, domain, hnode, root) {
		if (domain->root_pa != root)
			continue;

		if (inc_ref && WARN_ON_ONCE(!atomic_inc_not_zero(&domain->refcount)))
			return NULL;

		return domain;
	}

	return NULL;
}

struct dmar_domain *pkvm_get_iommu_domain_by_root(phys_addr_t root)
{
	struct dmar_domain *domain;

	pkvm_spin_lock(&iommu_domain_lock);
	domain = __pkvm_get_iommu_domain_locked(root, true);
	pkvm_spin_unlock(&iommu_domain_lock);

	return domain;
}

void __pkvm_put_iommu_domain(struct dmar_domain *domain)
{
	WARN_ON_ONCE(atomic_dec_if_positive(&domain->refcount) <= 0);
}

static unsigned int domain_pgsize_mask(struct intel_iommu *iommu,
				       bool use_first_level)
{
	unsigned int mask = BIT(PG_LEVEL_4K) | BIT(PG_LEVEL_2M);

	if (!pkvm_iommu_superpages_enabled())
		return BIT(PG_LEVEL_4K);

	if (use_first_level) {
		if (cap_fl1gp_support(iommu->cap))
			mask |= BIT(PG_LEVEL_1G);
	} else {
		unsigned int superpage = cap_super_page_val(iommu->cap);

		if (!(superpage & BIT(0)))
			mask &= ~BIT(PG_LEVEL_2M);
		if (superpage & BIT(1))
			mask |= BIT(PG_LEVEL_1G);
	}

	return mask;
}

static int domain_iova_bits(struct intel_iommu *iommu,
			    bool use_first_level, u8 agaw, u8 *iova_bits)
{
	unsigned int width;

	if (agaw != 2 && agaw != 3)
		return -EINVAL;

	if (use_first_level) {
		if (!sm_supported(iommu) || !ecap_flts(iommu->ecap) ||
		    (agaw == 3 && !cap_fl5lp_support(iommu->cap)))
			return -EINVAL;
	} else if (sm_supported(iommu) && !ecap_slts(iommu->ecap)) {
		return -EINVAL;
	} else if (!(cap_sagaw(iommu->cap) & BIT(agaw))) {
		return -EINVAL;
	}

	width = min_t(unsigned int, 30 + agaw * LEVEL_STRIDE,
		      cap_mgaw(iommu->cap));
	if (use_first_level)
		width--;
	if (width < VTD_PAGE_SHIFT)
		return -EINVAL;

	*iova_bits = width;
	return 0;
}

static bool iommu_paging_structure_coherency(struct intel_iommu *iommu)
{
	return sm_supported(iommu) ?
			ecap_smpwc(iommu->ecap) : ecap_coherent(iommu->ecap);
}

/*
 * Check the domain properties that affect how an IOMMU walks and caches the
 * domain page tables. A domain may be shared by multiple IOMMUs, but only if
 * each IOMMU is compatible with the properties selected at allocation time.
 */
static bool iommu_domain_compatible(struct intel_iommu *iommu,
				    struct dmar_domain *domain)
{
	u8 iova_bits;

	if (domain == &pt_domain)
		return (!sm_supported(iommu) || ecap_slts(iommu->ecap)) &&
		       (cap_sagaw(iommu->cap) & BIT(domain->agaw));

	if (domain_iova_bits(iommu, domain->use_first_level, domain->agaw,
			     &iova_bits))
		return false;
	if (domain->iova_bits > iova_bits)
		return false;
	if (domain->pgt.cap.allowed_pgsz &
	    ~domain_pgsize_mask(iommu, domain->use_first_level))
		return false;
	if (!iommu_paging_structure_coherency(iommu) &&
	    !domain->needs_cpu_flush)
		return false;

	return true;
}

static int iommu_domain_get_did(struct intel_iommu *iommu,
				struct dmar_domain *domain)
{
	struct iommu_domain_info *info = &domain->iommu_info[iommu->idx];
	unsigned long ndids, bit;
	u16 did;

	ndids = min_t(unsigned long, cap_ndoms(iommu->cap) - IDA_START_DID,
		      PKVM_MAX_DOMAIN_NUM);

	pkvm_spin_lock(&iommu->did_lock);
	if (!info->refcnt) {
		bit = find_first_zero_bit(iommu->did_map, ndids);
		if (bit >= ndids) {
			pkvm_spin_unlock(&iommu->did_lock);
			pkvm_err("%s: iommu%d: out of domain IDs\n", __func__,
				 iommu->seq_id);
			return -ENOSPC;
		}
		__set_bit(bit, iommu->did_map);
		info->iommu = iommu;
		info->did = IDA_START_DID + bit;
	}
	info->refcnt++;
	did = info->did;
	pkvm_spin_unlock(&iommu->did_lock);

	return did;
}

static void iommu_domain_put_did(struct intel_iommu *iommu,
				 struct dmar_domain *domain)
{
	struct iommu_domain_info *info = &domain->iommu_info[iommu->idx];

	pkvm_spin_lock(&iommu->did_lock);
	if (WARN_ON_ONCE(!info->refcnt || info->iommu != iommu)) {
		pkvm_spin_unlock(&iommu->did_lock);
		return;
	}
	if (!--info->refcnt) {
		__clear_bit(info->did - IDA_START_DID, iommu->did_map);
		info->iommu = NULL;
		info->did = 0;
	}
	pkvm_spin_unlock(&iommu->did_lock);
}

struct dmar_domain *pkvm_get_iommu_domain(phys_addr_t root,
					  struct intel_iommu *iommu, u16 *did)
{
	struct dmar_domain *domain;
	int ret;

	if (!root) {
		domain = &pt_domain;
		if (!iommu_domain_compatible(iommu, domain))
			return NULL;
		*did = FLPT_DEFAULT_DID;
	} else {
		pkvm_spin_lock(&iommu_domain_lock);
		domain = __pkvm_get_iommu_domain_locked(root, true);
		pkvm_spin_unlock(&iommu_domain_lock);
		if (!domain)
			return NULL;

		if (!iommu_domain_compatible(iommu, domain)) {
			pkvm_err("%s: domain[root:%llx] is incompatible with iommu%d\n",
				 __func__, root, iommu->seq_id);
			__pkvm_put_iommu_domain(domain);
			return NULL;
		}

		ret = iommu_domain_get_did(iommu, domain);
		if (ret < 0) {
			__pkvm_put_iommu_domain(domain);
			return NULL;
		}
		*did = ret;
	}

	/* Caching mode may retain non-present second-stage translations. */
	if (!domain->use_first_level && cap_caching_mode(iommu->cap))
		WRITE_ONCE(domain->iotlb_sync_map, true);

	return domain;
}

/*
 * Retrieve the domain without incrementing refcount.
 * This is useful when there is a refcount on the domain which is guaranteed
 * to be >1 (at least one reference).
 */
struct dmar_domain *pkvm_find_iommu_domain(phys_addr_t root, u16 did,
					   struct intel_iommu *iommu)
{
	struct dmar_domain *domain;

	if (did == FLPT_DEFAULT_DID)
		return &pt_domain;

	pkvm_spin_lock(&iommu_domain_lock);
	domain = __pkvm_get_iommu_domain_locked(root, false);
	/*
	 * root passed in here is derived from a valid context/pasid entry.
	 * Hence it's a pKVM bug if this root can't resolve to a domain.
	 */
	BUG_ON(!domain || atomic_read(&domain->refcount) <= 1 ||
	       !iommu_domain_compatible(iommu, domain));
	pkvm_spin_unlock(&iommu_domain_lock);

	return domain;
}

void pkvm_put_iommu_domain(struct dmar_domain *domain,
			   struct intel_iommu *iommu)
{
	if (domain == &pt_domain)
		return;

	iommu_domain_put_did(iommu, domain);
	__pkvm_put_iommu_domain(domain);
}

static void free_domain_memcache(struct dmar_domain *domain,
				 struct pkvm_memcache *teardown_mc)
{
	struct pkvm_memcache *mc = &domain->mc;

	while (mc->count) {
		void *addr = pop_pkvm_memcache_page(mc, pkvm_phys_to_virt);

		push_pkvm_memcache_page(teardown_mc, addr, pkvm_virt_to_host_gpa);
		pkvm_hyp_donate_host(__pkvm_pa(addr), VTD_PAGE_SIZE, false);
	}
}

int pkvm_free_iommu_domain(phys_addr_t root, struct pkvm_memcache *teardown_mc)
{
	struct dmar_domain *domain;
	int ret;

	pkvm_spin_lock(&iommu_domain_lock);

	domain = __pkvm_get_iommu_domain_locked(root, false);
	if (!domain) {
		pkvm_spin_unlock(&iommu_domain_lock);
		pkvm_err("%s: no domain exists for root: %llx\n", __func__, root);
		return -EINVAL;
	}

	if (atomic_cmpxchg(&domain->refcount, 1, 0) != 1) {
		pkvm_err("%s: domain[root:%llx] has users, refcount %d\n",
			 __func__, domain->root_pa, atomic_read(&domain->refcount));
		pkvm_spin_unlock(&iommu_domain_lock);
		return -EBUSY;
	}

	ret = pkvm_iommu_pgtable_destroy(domain);
	if (ret) {
		atomic_set(&domain->refcount, 1);
		pkvm_spin_unlock(&iommu_domain_lock);
		return ret;
	}
	free_domain_memcache(domain, teardown_mc);

	pkvm_dbg("%s: freeing domain[root: %llx], freed pages: %lu\n",
		 __func__, domain->root_pa, teardown_mc->count);

	hash_del(&domain->hnode);
	__clear_bit(domain->index, iommu_domains_bitmap);
	memset(domain, 0, sizeof(struct dmar_domain));
	pkvm_spin_unlock(&iommu_domain_lock);

	return 0;
}

struct dmar_domain *pkvm_alloc_iommu_domain(struct intel_iommu *iommu,
					    phys_addr_t root, u8 agaw,
					    bool use_first_level)
{
	struct dmar_domain *domain;
	unsigned long index;
	u8 iova_bits;
	int ret;

	if (!iommu || !root || !PAGE_ALIGNED(root))
		return ERR_PTR(-EINVAL);

	ret = domain_iova_bits(iommu, use_first_level, agaw, &iova_bits);
	if (ret)
		return ERR_PTR(ret);

	pkvm_spin_lock(&iommu_domain_lock);
	domain = __pkvm_get_iommu_domain_locked(root, false);
	if (unlikely(domain)) {
		pkvm_spin_unlock(&iommu_domain_lock);
		return ERR_PTR(-EEXIST);
	}

	index = find_first_zero_bit(iommu_domains_bitmap, PKVM_MAX_DOMAIN_NUM);
	if (index < PKVM_MAX_DOMAIN_NUM) {
		__set_bit(index, iommu_domains_bitmap);
		domain = &iommu_domains[index];
		INIT_LIST_HEAD(&domain->cache_tags);
		domain->root_pa = root;
		domain->use_first_level = use_first_level;
		domain->needs_cpu_flush = !iommu_paging_structure_coherency(iommu);
		domain->agaw = agaw;
		domain->iova_bits = iova_bits;
		pkvm_iommu_pgtable_init(domain,
					domain_pgsize_mask(iommu, use_first_level));
		domain->index = index;
		domain->qi_batch = &domain->_qi_batch;
		atomic_set(&domain->refcount, 1);
		pkvm_spin_lock_init(&domain->lock);
		pkvm_spin_lock_init(&domain->cache_lock);
		hash_add(iommu_domain_hasht, &domain->hnode, root);
		pkvm_dbg("%s: allocated domain root: %llx\n", __func__, root);
	} else {
		domain = ERR_PTR(-ENOMEM);
	}
	pkvm_spin_unlock(&iommu_domain_lock);

	return domain;
}
