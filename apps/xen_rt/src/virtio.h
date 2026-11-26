/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APOLLO_XEN_RT_VIRTIO_H
#define APOLLO_XEN_RT_VIRTIO_H

#include <stdint.h>

void apollo_virtio_heartbeat(uint32_t window);
void apollo_virtio_start(uint16_t domid);

#endif
