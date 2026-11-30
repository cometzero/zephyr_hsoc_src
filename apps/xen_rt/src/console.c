/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/xen/events.h>
#include <zephyr/xen/generic.h>
#include <zephyr/xen/hvm.h>
#include <zephyr/xen/public/hvm/params.h>
#include <zephyr/xen/public/io/console.h>
#include "console.h"

#define CONSOLE_NODE DT_CHOSEN(zephyr_console)
#define BOOT_CONSOLE DEVICE_DT_GET(DT_PHANDLE(CONSOLE_NODE, boot_console))
#define BOOT_RX_UART DT_PHANDLE(CONSOLE_NODE, boot_rx_uart)
#define INIT_PRIORITY UTIL_INC(CONFIG_XEN_HVC_INIT_PRIORITY)

static struct xencons_interface *ring;
static evtchn_port_t port;
static struct k_spinlock ring_lock;
static atomic_t dropped;
static mm_reg_t boot_rx;

const char *apollo_console_transport(void)
{
	return ring ? "pv-ring" : "consoleio";
}

uint32_t apollo_console_dropped(void)
{
	return atomic_get(&dropped);
}

static int console_init(const struct device *dev)
{
	uint64_t pfn, event;
	mm_reg_t address;
	int rc = hvm_get_parameter(HVM_PARAM_CONSOLE_PFN, DOMID_SELF, &pfn);

	if (!rc) {
		rc = hvm_get_parameter(HVM_PARAM_CONSOLE_EVTCHN, DOMID_SELF, &event);
	}
	if (rc) {
		return rc;
	}
	if (!pfn && !event) {
#if DT_NODE_HAS_PROP(CONSOLE_NODE, boot_rx_uart)
		device_map(&boot_rx, DT_REG_ADDR(BOOT_RX_UART), DT_REG_SIZE(BOOT_RX_UART),
			   K_MEM_CACHE_NONE);
#endif
		return device_is_ready(BOOT_CONSOLE) ? 0 : -ENODEV;
	}
	if (!pfn || pfn > (UINTPTR_MAX >> XEN_PAGE_SHIFT) || !event ||
	    event >= EVTCHN_2L_NR_CHANNELS) {
		return -EINVAL;
	}
	device_map(&address, pfn << XEN_PAGE_SHIFT, XEN_PAGE_SIZE, K_MEM_CACHE_WB);
	ring = (struct xencons_interface *)address;
	port = event;
	return 0;
}

static void console_poll_out(const struct device *dev, unsigned char ch)
{
	if (!ring) {
		uart_poll_out(BOOT_CONSOLE, ch);
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&ring_lock);
	uint32_t prod = __atomic_load_n(&ring->out_prod, __ATOMIC_RELAXED);
	uint32_t cons = __atomic_load_n(&ring->out_cons, __ATOMIC_ACQUIRE);
	bool wake = false;

	/* A stopped consumer must never delay the periodic thread or an ISR. */
	if (prod - cons < sizeof(ring->out)) {
		ring->out[MASK_XENCONS_IDX(prod, ring->out)] = ch;
		__atomic_store_n(&ring->out_prod, prod + 1, __ATOMIC_RELEASE);
		wake = prod == cons || ch == '\n';
	} else {
		atomic_inc(&dropped);
	}
	k_spin_unlock(&ring_lock, key);
	if (wake) {
		notify_evtchn(port);
	}
}

static int console_poll_in(const struct device *dev, unsigned char *ch)
{
	if (boot_rx) {
		if (sys_read32(boot_rx + 0x18) & BIT(4)) { /* PL011 UARTFR.RXFE */
			return -1;
		}
		*ch = sys_read32(boot_rx) & 0xff;
		return 0;
	}
	if (!ring) {
		/* Non-hardware guests receive no serial input through CONSOLEIO_read. */
		return -1;
	}

	k_spinlock_key_t key = k_spin_lock(&ring_lock);
	uint32_t cons = __atomic_load_n(&ring->in_cons, __ATOMIC_RELAXED);
	uint32_t count = __atomic_load_n(&ring->in_prod, __ATOMIC_ACQUIRE) - cons;

	if (count && count <= sizeof(ring->in)) {
		*ch = ring->in[MASK_XENCONS_IDX(cons, ring->in)];
		__atomic_store_n(&ring->in_cons, cons + 1, __ATOMIC_RELEASE);
	}
	k_spin_unlock(&ring_lock, key);
	if (!count || count > sizeof(ring->in)) {
		return -1;
	}
	notify_evtchn(port);
	return 0;
}

static DEVICE_API(uart, console_api) = {
	.poll_in = console_poll_in,
	.poll_out = console_poll_out,
};

BUILD_ASSERT(INIT_PRIORITY < CONFIG_CONSOLE_INIT_PRIORITY);
DEVICE_DT_DEFINE(CONSOLE_NODE, console_init, NULL, NULL, NULL, PRE_KERNEL_1, INIT_PRIORITY,
		 &console_api);
