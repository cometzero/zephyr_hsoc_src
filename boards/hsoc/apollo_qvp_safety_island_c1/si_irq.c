/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <string.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>

#define TIMER DT_NODELABEL(cl1_timer)
#define WDT DT_NODELABEL(cl1_wdt)
#define CNTPCT DT_REG_ADDR(TIMER)
#define CNTFRQ (CNTPCT + 0x10)
#define CNTP_CVAL (CNTPCT + 0x20)
#define CNTP_CTL (CNTPCT + 0x2c)
#define WCS DT_REG_ADDR(WDT)
#define WOR (WCS + 0x08)
#define WCV (WCS + 0x10)

static K_SEM_DEFINE(done, 0, 1);
static atomic_t hits;
static uint32_t cause;

static void expiry(const void *arg)
{
	uintptr_t ctl = (uintptr_t)arg;

	cause = sys_read32(ctl);
	sys_write32(0, ctl);
	barrier_dsync_fence_full();
	atomic_inc(&hits);
	k_sem_give(&done);
}

/* The two MMIO frames support only aligned 32-bit transactions. */
static uint64_t read_pair(uintptr_t reg)
{
	uint32_t hi, lo;

	do {
		hi = sys_read32(reg + 4);
		lo = sys_read32(reg);
	} while (hi != sys_read32(reg + 4));
	return ((uint64_t)hi << 32) | lo;
}

static void write_pair(uintptr_t reg, uint64_t value)
{
	sys_write32(value >> 32, reg + 4);
	sys_write32((uint32_t)value, reg);
}

static int cmd_si_irq(const struct shell *sh, size_t argc, char **argv)
{
	bool wdt = !strcmp(argv[1], "ws0");
	unsigned int irq = wdt ? DT_IRQN(WDT) : DT_IRQN(TIMER);
	uintptr_t ctl = wdt ? WCS : CNTP_CTL;
	uintptr_t compare = wdt ? WCV : CNTP_CVAL;
	uint32_t expected = BIT(0) | (wdt ? BIT(1) : BIT(2));
	int rc = 0;

	if (!wdt && strcmp(argv[1], "timer")) {
		return -EINVAL;
	}
	if (sys_read32(ctl) || irq_is_enabled(irq) || arm_gic_irq_is_pending(irq)) {
		return -EBUSY;
	}
	uint64_t saved = read_pair(compare);
	uint64_t offset = wdt ? read_pair(WOR) : 0;

	if (wdt) {
		IRQ_CONNECT(DT_IRQN(WDT), DT_IRQ(WDT, priority), expiry, (void *)WCS,
			    DT_IRQ(WDT, flags));
		write_pair(WOR, CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC);
	} else {
		IRQ_CONNECT(DT_IRQN(TIMER), DT_IRQ(TIMER, priority), expiry, (void *)CNTP_CTL,
			    DT_IRQ(TIMER, flags));
	}
	k_sem_reset(&done);
	atomic_clear(&hits);
	irq_enable(irq);
	for (int n = 1; n <= 2; n++) {
		if (!wdt) {
			write_pair(CNTP_CVAL, read_pair(CNTPCT) + sys_read32(CNTFRQ) / 10);
		}
		sys_write32(BIT(0), ctl);
		/* WS0 at 1 s. Disarm before WS1 at 2 s even if delivery fails. */
		rc = k_sem_take(&done, K_MSEC(1500));
		if (rc) {
			sys_write32(0, ctl);
			break;
		}
		uint32_t clear = sys_read32(ctl);
		bool pending = arm_gic_irq_is_pending(irq);

		shell_print(sh, "SI_IRQ intid=%u hits=%ld cause=%u clear=%u pending=%u",
			    irq, (long)atomic_get(&hits), cause, clear, pending);
		if (atomic_get(&hits) != n || cause != expected || clear || pending) {
			rc = -EIO;
			break;
		}
	}
	irq_disable(irq);
	if (wdt) {
		write_pair(WOR, offset);
	}
	write_pair(compare, saved);
	return rc;
}

SHELL_CMD_ARG_REGISTER(si_irq, NULL, "Exercise CL1 timer or ws0 twice", cmd_si_irq, 2, 0);
