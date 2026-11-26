/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APOLLO_XEN_RT_GRANTS_H
#define APOLLO_XEN_RT_GRANTS_H

#include <stdbool.h>
#include <stdint.h>

#define APOLLO_GRANT_PAGE_SIZE 4096U
#define APOLLO_GRANT_PAGES 10U

int grant_open(void);
int grant_page(unsigned int slot, uint16_t peer, void *page, bool readonly);
uint64_t grant_dma_address(unsigned int slot);
uint16_t grant_flags(unsigned int slot);
int grant_revoke_all(void);

#endif
