/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <stdlib.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/xen/events.h>
#include "console.h"

#ifdef CONFIG_APOLLO_RT_VIRTIO
#include "virtio.h"
#endif

#define SAMPLE_COUNT 100

struct timing_window {
	uint64_t jitter[SAMPLE_COUNT];
	uint32_t sequence;
	uint32_t missed;
};

K_MSGQ_DEFINE(windows, sizeof(struct timing_window), 2, 8);
BUILD_ASSERT(IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER));

static int self_domid(void)
{
	int port = alloc_unbound_event_channel(DOMID_SELF);
	struct evtchn_status status = { .dom = DOMID_SELF };
	int rc;
	int close_rc;

	if (port < 0) {
		return port;
	}
	status.port = port;
	rc = evtchn_status(&status);
	close_rc = evtchn_close(port);
	if (rc || close_rc) {
		return rc ? rc : close_rc;
	}
	if (status.status != EVTCHNSTAT_unbound || status.u.unbound.dom >= DOMID_FIRST_RESERVED) {
		return -EINVAL;
	}
	return status.u.unbound.dom;
}

static void periodic_worker(void *a, void *b, void *c)
{
	static struct timing_window window;
	const int64_t period = k_ms_to_ticks_ceil64(CONFIG_APOLLO_RT_PERIOD_MS);
	const uint64_t nominal = k_ticks_to_cyc_floor64(period);
	int64_t next = k_uptime_ticks() + period;
	uint64_t previous;
	size_t index = 0;

	k_sleep(K_TIMEOUT_ABS_TICKS(next));
	previous = k_cycle_get_64();
	next += period;
	for (;;) {
		k_sleep(K_TIMEOUT_ABS_TICKS(next));
		uint64_t now = k_cycle_get_64();
		uint64_t elapsed = now - previous;
		int64_t tick = k_uptime_ticks();

		previous = now;
		window.jitter[index++] = elapsed > nominal ? elapsed - nominal : nominal - elapsed;
		next += period;
		/* Count each release missed by an entire period, then resume on the original phase. */
		if (tick >= next) {
			uint32_t missed = (tick - next) / period + 1;

			window.missed += missed;
			next += missed * period;
		}
		if (index == SAMPLE_COUNT) {
			window.sequence++;
			(void)k_msgq_put(&windows, &window, K_NO_WAIT);
			window.missed = 0;
			index = 0;
		}
	}
}

K_THREAD_DEFINE(rt_periodic, 2048, periodic_worker, NULL, NULL, NULL, 0, 0, 100);

static int compare_cycles(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "APOLLO_DOMU command=status domid=%d period_ms=%u uptime_ms=%lld",
		    self_domid(), CONFIG_APOLLO_RT_PERIOD_MS, k_uptime_get());
	return 0;
}
SHELL_CMD_ARG_REGISTER(status, NULL, "Show domain ID, task period and uptime.", cmd_status, 1, 0);

int main(void)
{
	struct timing_window window;
	int domid = self_domid();

	if (domid < 0) {
		printk("APOLLO_DOMU self_id_error rc=%d\n", domid);
		return domid;
	}
	printk("APOLLO_DOMU ready domid=%d counter_hz=%u period_ms=%u console=%s\n", domid,
	       sys_clock_hw_cycles_per_sec(), CONFIG_APOLLO_RT_PERIOD_MS, apollo_console_transport());
#ifdef CONFIG_APOLLO_RT_VIRTIO
	apollo_virtio_start(domid);
#endif
	const struct shell *sh = shell_backend_uart_get_ptr();
	/* Xen and the recovery PV relay both publish complete console lines. */
	shell_prompt_change(sh, "domu:~$ \n");
	shell_start(sh);

	for (;;) {
		k_msgq_get(&windows, &window, K_FOREVER);
#ifdef CONFIG_APOLLO_RT_VIRTIO
		apollo_virtio_heartbeat(window.sequence);
#endif
		qsort(window.jitter, SAMPLE_COUNT, sizeof(window.jitter[0]), compare_cycles);
		printk("APOLLO_DOMU heartbeat domid=%d window=%u samples=%u uptime_ms=%lld "
		       "p99_jitter_ns=%llu max_jitter_ns=%llu deadline_miss=%u\n", domid,
		       window.sequence, SAMPLE_COUNT, k_uptime_get(),
		       k_cyc_to_ns_floor64(window.jitter[DIV_ROUND_UP(99 * SAMPLE_COUNT, 100) - 1]),
		       k_cyc_to_ns_floor64(window.jitter[SAMPLE_COUNT - 1]), window.missed);
	}
}
