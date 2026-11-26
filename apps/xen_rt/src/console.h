/* SPDX-License-Identifier: Apache-2.0 */
#ifndef APOLLO_XEN_RT_CONSOLE_H
#define APOLLO_XEN_RT_CONSOLE_H

#include <stdint.h>

const char *apollo_console_transport(void);
uint32_t apollo_console_dropped(void);

#endif
