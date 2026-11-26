/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>

#include "uart_loopback.h"

#define UART_NODE DT_NODELABEL(rt_uart2)
#define REG_OFFSET(index) ((index) << DT_PROP(UART_NODE, reg_shift))
#define IER_OFFSET REG_OFFSET(1U)
#define MCR_OFFSET REG_OFFSET(4U)
#define LSR_OFFSET REG_OFFSET(5U)
#define LSR_RX_READY BIT(0)
#define LSR_TX_EMPTY (BIT(5) | BIT(6))
#define MCR_LOOP BIT(4)
#define PROBE_BYTES 8

static const struct device *const uart = DEVICE_DT_GET(UART_NODE);
static K_SEM_DEFINE(received, 0, 1);
static uint8_t tx[PROBE_BYTES], rx[PROBE_BYTES];
static size_t tx_count, rx_count;
static unsigned int tx_irq, rx_irq;
static K_SEM_DEFINE(stop_wait, 0, 1);
static atomic_t stopping;
static bool loop_enabled, quiesced;
static uint32_t saved_mcr;

static void uart_isr(const struct device *dev, void *unused)
{
	if (atomic_get(&stopping) || !uart_irq_update(dev) || !uart_irq_is_pending(dev)) {
		return;
	}
	if (uart_irq_tx_ready(dev) && tx_count < PROBE_BYTES) {
		int n = uart_fifo_fill(dev, tx + tx_count, PROBE_BYTES - tx_count);

		tx_irq++;
		if (n > 0) {
			tx_count += n;
		}
		if (tx_count == PROBE_BYTES) {
			uart_irq_tx_disable(dev);
		}
	}
	if (uart_irq_rx_ready(dev) && rx_count < PROBE_BYTES) {
		int n = uart_fifo_read(dev, rx + rx_count, PROBE_BYTES - rx_count);

		rx_irq++;
		if (n > 0) {
			rx_count += n;
		}
		if (rx_count == PROBE_BYTES) {
			uart_irq_rx_disable(dev);
			k_sem_give(&received);
		}
	}
}

static void uart_worker(void *a, void *b, void *c)
{
	unsigned int seq = 0;
	int rc;

	if (atomic_get(&stopping)) {
		return;
	}
	if (!device_is_ready(uart)) {
		printk("APOLLO_DOMU uart2_unavailable\n");
		return;
	}
	rc = uart_irq_callback_user_data_set(uart, uart_isr, NULL);
	if (rc) {
		printk("APOLLO_DOMU uart2_callback_error rc=%d\n", rc);
		return;
	}
	/* NS16550 has no modem loopback API. Only change MCR through its mapped VA. */
	uintptr_t mcr = DEVICE_MMIO_GET(uart) + MCR_OFFSET;

	saved_mcr = sys_read32(mcr);
	sys_write32(saved_mcr | MCR_LOOP, mcr);
	loop_enabled = true;
	while (!atomic_get(&stopping)) {
		for (size_t i = 0; i < PROBE_BYTES; ++i) {
			tx[i] = (uint8_t)(0x31 + seq + i * 17);
		}
		tx_count = rx_count = 0;
		tx_irq = rx_irq = 0;
		uart_irq_rx_enable(uart);
		uart_irq_tx_enable(uart);
		rc = k_sem_take(&received, K_MSEC(500));
		uart_irq_tx_disable(uart);
		uart_irq_rx_disable(uart);
		if (atomic_get(&stopping)) {
			break;
		}
		if (rc || tx_count != PROBE_BYTES || rx_count != PROBE_BYTES ||
		    !tx_irq || !rx_irq || memcmp(rx, tx, PROBE_BYTES)) {
			printk("APOLLO_DOMU uart2_error seq=%u tx=%u rx=%u tx_irq=%u rx_irq=%u rc=%d\n",
			       seq, (unsigned int)tx_count, (unsigned int)rx_count, tx_irq, rx_irq, rc);
			return;
		}
		printk("APOLLO_DOMU uart2_loopback seq=%u intid=%u bytes=%u tx_irq=%u rx_irq=%u\n",
		       seq++, DT_IRQN(UART_NODE), PROBE_BYTES, tx_irq, rx_irq);
		k_sem_take(&stop_wait, K_SECONDS(2));
	}
}

K_THREAD_DEFINE(uart_loop, 2048, uart_worker, NULL, NULL, NULL, 5, 0, 200);

int apollo_uart2_quiesce(void)
{
	if (quiesced) {
		return 0;
	}
	if (!device_is_ready(uart)) {
		return -ENODEV;
	}

	/* Wake both possible waits. No ISR can submit another byte after the
	 * virtual SPI is masked, and the joined worker cannot re-enable it.
	 */
	irq_disable(DT_IRQN(UART_NODE));
	atomic_set(&stopping, 1);
	k_sem_give(&received);
	k_sem_give(&stop_wait);
	int rc = k_thread_join(uart_loop, K_MSEC(600));
	if (rc) {
		return rc;
	}
	uart_irq_tx_disable(uart);
	uart_irq_rx_disable(uart);
	uart_irq_err_disable(uart);
	rc = uart_irq_callback_user_data_set(uart, NULL, NULL);
	if (rc) {
		return rc;
	}

	uintptr_t base = DEVICE_MMIO_GET(uart);
	int64_t deadline = k_uptime_get() + 100;
	unsigned int drained = 0;
	uint32_t lsr, mcr, ier;
	do {
		lsr = sys_read32(base + LSR_OFFSET);
		if ((lsr & (LSR_TX_EMPTY | LSR_RX_READY)) == LSR_TX_EMPTY) {
			break;
		}
		unsigned char byte;
		if (uart_poll_in(uart, &byte) == 0) {
			drained++;
		} else {
			k_msleep(1);
		}
	} while (k_uptime_get() < deadline);
	if ((lsr & (LSR_TX_EMPTY | LSR_RX_READY)) != LSR_TX_EMPTY) {
		return -ETIMEDOUT;
	}
	mcr = loop_enabled ? saved_mcr : sys_read32(base + MCR_OFFSET);
	sys_write32(mcr & ~MCR_LOOP, base + MCR_OFFSET);
	mcr = sys_read32(base + MCR_OFFSET);
	ier = sys_read32(base + IER_OFFSET);
	if ((mcr & MCR_LOOP) || ier) {
		return -EIO;
	}
	quiesced = true;
	printk("APOLLO_DOMU uart2_quiesced intid=%u ier=0x%x mcr=0x%x lsr=0x%x drained=%u\n",
	       DT_IRQN(UART_NODE), ier, mcr, lsr, drained);
	return 0;
}
