/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <stdint.h>

#define __XEN_INTERFACE_VERSION__ CONFIG_XEN_INTERFACE_VERSION
#include <public/grant_table.h>
#include <public/memory.h>
#include <zephyr/arch/arm64/hypercall.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/sys/device_mmio.h>
#include "grants.h"

/* Own one v1 grant frame. Leave Xen's preseeded Xenstore/console refs intact. */
static grant_entry_v1_t *table;
BUILD_ASSERT(!IS_ENABLED(CONFIG_XEN_GRANT_TABLE));
BUILD_ASSERT(CONFIG_MMU_PAGE_SIZE == APOLLO_GRANT_PAGE_SIZE);
BUILD_ASSERT((GNTTAB_NR_RESERVED_ENTRIES + APOLLO_GRANT_PAGES) * sizeof(*table) <= APOLLO_GRANT_PAGE_SIZE);

int grant_open(void)
{
	struct gnttab_get_version version = { .dom = DOMID_SELF };
	uintptr_t base = DT_REG_ADDR_BY_IDX(DT_NODELABEL(hypervisor), 0);
	struct xen_add_to_physmap map = {
		.domid = DOMID_SELF, .space = XENMAPSPACE_grant_table,
		.idx = 0, .gpfn = base / APOLLO_GRANT_PAGE_SIZE,
	};
	mm_reg_t mapping;
	int rc;

	if (table) {
		return 0;
	}
	rc = HYPERVISOR_grant_table_op(GNTTABOP_get_version, &version, 1);
	if (rc || version.version != 1) {
		return rc ? rc : -ENOTSUP;
	}
	rc = HYPERVISOR_memory_op(XENMEM_add_to_physmap, &map);
	if (rc) {
		return rc;
	}
	device_map(&mapping, base, APOLLO_GRANT_PAGE_SIZE, K_MEM_CACHE_WB);
	table = (void *)mapping;
	return 0;
}

int grant_page(unsigned int slot, uint16_t peer, void *page, bool readonly)
{
	uintptr_t phys = k_mem_phys_addr(page);
	grant_entry_v1_t *entry;

	if (!table || slot >= APOLLO_GRANT_PAGES || peer >= DOMID_FIRST_RESERVED ||
	    phys % APOLLO_GRANT_PAGE_SIZE || phys / APOLLO_GRANT_PAGE_SIZE > UINT32_MAX) {
		return -EINVAL;
	}
	entry = &table[GNTTAB_NR_RESERVED_ENTRIES + slot];
	if (__atomic_load_n(&entry->flags, __ATOMIC_ACQUIRE)) {
		return -EBUSY;
	}
	entry->domid = peer;
	entry->frame = phys / APOLLO_GRANT_PAGE_SIZE;
	__atomic_store_n(&entry->flags, GTF_permit_access | (readonly ? GTF_readonly : 0), __ATOMIC_RELEASE);
	return 0;
}

uint64_t grant_dma_address(unsigned int slot)
{
	return BIT64(63) | ((uint64_t)(GNTTAB_NR_RESERVED_ENTRIES + slot) * APOLLO_GRANT_PAGE_SIZE);
}

uint16_t grant_flags(unsigned int slot)
{
	return __atomic_load_n(&table[GNTTAB_NR_RESERVED_ENTRIES + slot].flags, __ATOMIC_ACQUIRE);
}

int grant_revoke_all(void)
{
	int rc = 0;

	if (!table) {
		return 0;
	}
	for (unsigned int i = 0; i < APOLLO_GRANT_PAGES; ++i) {
		grant_entry_v1_t *entry = &table[GNTTAB_NR_RESERVED_ENTRIES + i];
		uint16_t flags = __atomic_load_n(&entry->flags, __ATOMIC_ACQUIRE);

		if (!flags) {
			continue;
		}
		if ((flags & (GTF_reading | GTF_writing)) ||
		    !__atomic_compare_exchange_n(&entry->flags, &flags, 0, false,
						 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			rc = -EBUSY; /* Never reuse a page that Xen reports as mapped. */
		}
	}
	return rc;
}
