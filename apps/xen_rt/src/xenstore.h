/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APOLLO_XEN_RT_XENSTORE_H
#define APOLLO_XEN_RT_XENSTORE_H

#include <stdbool.h>
#include <stdint.h>

struct backend_info {
	uint16_t domid;
	uint64_t generation;
	bool ready;
	bool quiesce;
	bool reset_safe; /* DomD is still servicing MMIO while the frontend drains. */
};

int xs_connect(void);
int xs_report_window(uint16_t self, uint32_t window, uint32_t rng, uint32_t block);
int xs_backend(uint16_t self, struct backend_info *backend);
int xs_quiesced(uint16_t self, uint64_t generation);
int xs_shutdown_pending(uint16_t self, unsigned int *reason);
int xs_consume_shutdown(uint16_t self, unsigned int reason);

#endif
