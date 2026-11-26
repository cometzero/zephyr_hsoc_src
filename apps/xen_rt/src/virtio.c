/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <zephyr/arch/arm64/hypercall.h>
#include <zephyr/dt-bindings/interrupt-controller/arm-gic.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/xen/public/sched.h>
#include "grants.h"
#include "virtio.h"
#include "uart_loopback.h"
#include "xenstore.h"

/* Virtio 1.2 MMIO v2 registers and split-ring layout, little-endian. */
enum mmio_reg {
	MAGIC = 0, VERSION = 0x04, DEVICE_ID = 0x08,
	DEVICE_FEATURES = 0x10, DEVICE_FEATURES_SEL = 0x14,
	DRIVER_FEATURES = 0x20, DRIVER_FEATURES_SEL = 0x24,
	QUEUE_SEL = 0x30, QUEUE_NUM_MAX = 0x34, QUEUE_NUM = 0x38, QUEUE_READY = 0x44,
	QUEUE_NOTIFY = 0x50, INTERRUPT_STATUS = 0x60, INTERRUPT_ACK = 0x64, STATUS = 0x70,
	QUEUE_DESC = 0x80, QUEUE_AVAIL = 0x90, QUEUE_USED = 0xa0,
	CONFIG_GENERATION = 0xfc, DEVICE_CONFIG = 0x100,
};

enum {
	RNG_ID = 4, BLOCK_ID = 2, QSIZE = 8, RNG_BYTES = 32, SECTOR_BYTES = 512,
	ACKNOWLEDGE = 1, DRIVER = 2, DRIVER_OK = 4, FEATURES_OK = 8,
	DESC_NEXT = 1, DESC_WRITE = 2, IRQ_USED = 1,
};

struct descriptor {
	uint64_t addr;
	uint32_t len;
	uint16_t flags, next;
};

struct used_element {
	uint32_t id, len;
};

struct block_request {
	uint32_t type, reserved;
	uint64_t sector;
};

union grant_buffer {
	struct descriptor desc[QSIZE];
	struct { uint16_t flags, index, ring[QSIZE]; } avail;
	struct { uint16_t flags, index; struct used_element ring[QSIZE]; } used;
	struct block_request request;
	struct { uint8_t data[SECTOR_BYTES], status; } reply;
	uint8_t page[APOLLO_GRANT_PAGE_SIZE];
} __aligned(APOLLO_GRANT_PAGE_SIZE);

enum page_index { DESCRIPTORS, AVAILABLE, USED, REQUEST_HEADER, REPLY, DEVICE_PAGES };
static union grant_buffer pages[2][DEVICE_PAGES];

BUILD_ASSERT(!IS_ENABLED(CONFIG_BIG_ENDIAN));
BUILD_ASSERT(sizeof(struct descriptor) == 16 && sizeof(struct block_request) == 16);
BUILD_ASSERT(sizeof(union grant_buffer) == APOLLO_GRANT_PAGE_SIZE);
BUILD_ASSERT(APOLLO_GRANT_PAGES == 2 * DEVICE_PAGES);

struct virtio_device {
	unsigned int id, irq, instance;
	uintptr_t ipa;
	mm_reg_t mmio;
	struct k_sem completion;
	uint32_t irqs, requests;
	uint16_t next;
	bool identified;
};

#define RT_DEVICE(node, device_id, n) { .id = device_id, .irq = DT_IRQN(node), \
	.instance = n, .ipa = DT_REG_ADDR(node) }

static struct virtio_device devices[] = {
	RT_DEVICE(DT_NODELABEL(rt_rng), RNG_ID, 0),
	RT_DEVICE(DT_NODELABEL(rt_block), BLOCK_ID, 1),
};
static uint16_t self;
static atomic_t completed_window;

void apollo_virtio_heartbeat(uint32_t window)
{
	atomic_set(&completed_window, window);
}

static void mmio_write(const struct virtio_device *d, enum mmio_reg reg, uint32_t value)
{
	sys_write32(value, d->mmio + reg);
}

static uint32_t mmio_read(const struct virtio_device *d, enum mmio_reg reg)
{
	return sys_read32(d->mmio + reg);
}

static uint64_t dma_address(const struct virtio_device *d, enum page_index index)
{
	return grant_dma_address(d->instance * DEVICE_PAGES + index);
}

static void queue_address(const struct virtio_device *d, enum mmio_reg reg, enum page_index index)
{
	uint64_t address = dma_address(d, index);

	mmio_write(d, reg, (uint32_t)address);
	mmio_write(d, reg + 4, address >> 32);
}

static void completion_isr(const void *arg)
{
	struct virtio_device *d = (void *)arg;

	/* Never wait for an IOREQ response while handling the RT guest's interrupts. */
	irq_disable(d->irq);
	d->irqs++;
	k_sem_give(&d->completion);
}

static int reset_device(struct virtio_device *d)
{
	mmio_write(d, STATUS, 0);
	for (int i = 0; i < 100; ++i) {
		if (!mmio_read(d, STATUS)) {
			return 0;
		}
		k_sleep(K_MSEC(1));
	}
	return -ETIMEDOUT;
}

static int probe(struct virtio_device *d, uint16_t peer)
{
	union grant_buffer *mem = pages[d->instance];
	uint32_t lo = d->id == BLOCK_ID ? BIT(5) : 0; /* VIRTIO_BLK_F_RO */
	uint32_t hi = BIT(0) | BIT(1); /* VIRTIO_F_VERSION_1 and VIRTIO_F_ACCESS_PLATFORM */
	uint32_t status = ACKNOWLEDGE | DRIVER;
	int rc;

	if (mmio_read(d, MAGIC) != 0x74726976 || mmio_read(d, VERSION) != 2 ||
	    mmio_read(d, DEVICE_ID) != d->id) {
		return -ENODEV;
	}
	d->identified = true;
	rc = reset_device(d);
	if (rc) {
		return rc;
	}
	mmio_write(d, STATUS, ACKNOWLEDGE);
	mmio_write(d, STATUS, status);
	mmio_write(d, DEVICE_FEATURES_SEL, 0);
	if ((mmio_read(d, DEVICE_FEATURES) & lo) != lo) {
		return -ENOTSUP;
	}
	mmio_write(d, DEVICE_FEATURES_SEL, 1);
	if ((mmio_read(d, DEVICE_FEATURES) & hi) != hi) {
		return -ENOTSUP;
	}
	mmio_write(d, DRIVER_FEATURES_SEL, 0);
	mmio_write(d, DRIVER_FEATURES, lo);
	mmio_write(d, DRIVER_FEATURES_SEL, 1);
	mmio_write(d, DRIVER_FEATURES, hi);
	status |= FEATURES_OK;
	mmio_write(d, STATUS, status);
	if (!(mmio_read(d, STATUS) & FEATURES_OK)) {
		return -ENOTSUP;
	}
	mmio_write(d, QUEUE_SEL, 0);
	if (mmio_read(d, QUEUE_NUM_MAX) < QSIZE || mmio_read(d, QUEUE_READY)) {
		return -EINVAL;
	}
	if (d->id == BLOCK_ID) {
		uint32_t gen = mmio_read(d, CONFIG_GENERATION);
		uint64_t capacity = mmio_read(d, DEVICE_CONFIG);
		capacity |= (uint64_t)mmio_read(d, DEVICE_CONFIG + 4) << 32;
		if (gen != mmio_read(d, CONFIG_GENERATION) || !capacity) {
			return -EINVAL;
		}
	}
	memset(mem, 0, sizeof(pages[0]));
	for (unsigned int i = 0; i < DEVICE_PAGES; ++i) {
		if (i == REQUEST_HEADER && d->id == RNG_ID) {
			continue;
		}
		rc = grant_page(d->instance * DEVICE_PAGES + i, peer, mem[i].page,
				i != USED && i != REPLY);
		if (rc) {
			return rc;
		}
	}
	mmio_write(d, QUEUE_NUM, QSIZE);
	queue_address(d, QUEUE_DESC, DESCRIPTORS);
	queue_address(d, QUEUE_AVAIL, AVAILABLE);
	queue_address(d, QUEUE_USED, USED);
	barrier_dmem_fence_full();
	mmio_write(d, QUEUE_READY, 1);
	if (mmio_read(d, QUEUE_READY) != 1) {
		return -EIO;
	}
	d->next = 0;
	d->irqs = d->requests = 0;
	k_sem_reset(&d->completion);
	irq_enable(d->irq);
	mmio_write(d, STATUS, status | DRIVER_OK);
	printk("APOLLO_DOMU virtio_probe id=%u peer=%u ipa=0x%lx intid=%u features_hi=0x%x features_lo=0x%x\n",
	       d->id, peer, (unsigned long)d->ipa, d->irq, hi, lo);
	printk("APOLLO_DOMU virtqueue id=%u qsize=%u desc=%016llx avail=%016llx used=%016llx peer=%u\n",
	       d->id, QSIZE, (unsigned long long)dma_address(d, DESCRIPTORS),
	       (unsigned long long)dma_address(d, AVAILABLE), (unsigned long long)dma_address(d, USED), peer);
	return 0;
}

static int submit(struct virtio_device *d)
{
	union grant_buffer *mem = pages[d->instance];
	struct descriptor *desc = mem[DESCRIPTORS].desc;
	uint16_t slot = d->next % QSIZE;
	unsigned int len = d->id == RNG_ID ? RNG_BYTES : SECTOR_BYTES;
	uint32_t expected = len + (d->id == BLOCK_ID);
	int64_t deadline;

	memset(&mem[REPLY].reply, 0, sizeof(mem[REPLY].reply));
	mem[REPLY].reply.status = 0xff;
	if (d->id == RNG_ID) {
		desc[0] = (struct descriptor){dma_address(d, REPLY), len, DESC_WRITE, 0};
	} else {
		mem[REQUEST_HEADER].request = (struct block_request){ .type = 0, .sector = 0 };
		desc[0] = (struct descriptor){dma_address(d, REQUEST_HEADER), sizeof(struct block_request),
					      DESC_NEXT, 1};
		desc[1] = (struct descriptor){dma_address(d, REPLY), len, DESC_WRITE | DESC_NEXT, 2};
		desc[2] = (struct descriptor){dma_address(d, REPLY) + SECTOR_BYTES, 1, DESC_WRITE, 0};
	}
	mem[AVAILABLE].avail.ring[slot] = 0;
	__atomic_store_n(&mem[AVAILABLE].avail.index, (uint16_t)(d->next + 1), __ATOMIC_RELEASE);
	barrier_dmem_fence_full();
	mmio_write(d, QUEUE_NOTIFY, 0);
	deadline = k_uptime_get() + 500;
	for (;;) {
		int64_t left = deadline - k_uptime_get();
		if (left <= 0 || k_sem_take(&d->completion, K_MSEC(left))) {
			return -ETIMEDOUT;
		}
		uint32_t reasons = mmio_read(d, INTERRUPT_STATUS);
		if (reasons) {
			mmio_write(d, INTERRUPT_ACK, reasons);
		}
		irq_enable(d->irq);
		if (reasons & IRQ_USED) {
			break;
		}
	}
	if (__atomic_load_n(&mem[USED].used.index, __ATOMIC_ACQUIRE) != (uint16_t)(d->next + 1) ||
	    mem[USED].used.ring[slot].id != 0 || mem[USED].used.ring[slot].len != expected) {
		return -EPROTO;
	}
	d->next++;
	if (d->id == RNG_ID) {
		uint8_t nonzero = 0;

		for (unsigned int i = 0; i < len; ++i) {
			nonzero |= mem[REPLY].reply.data[i];
		}
		if (!nonzero) {
			return -ENODATA;
		}
	} else {
		if (mem[REPLY].reply.status != 0) {
			return -EIO;
		}
		for (unsigned int i = 0; i < len; ++i) {
			if (mem[REPLY].reply.data[i] != (uint8_t)(i + 0x31)) {
				return -EBADMSG;
			}
		}
	}
	if (!d->requests) {
		unsigned int slot_base = d->instance * DEVICE_PAGES;
		printk("APOLLO_DOMU grant_flags id=%u desc=%x avail=%x used=%x reply=%x\n",
		       d->id, grant_flags(slot_base + DESCRIPTORS), grant_flags(slot_base + AVAILABLE),
		       grant_flags(slot_base + USED), grant_flags(slot_base + REPLY));
	}
	uint32_t crc = crc32_ieee(mem[REPLY].reply.data, len);
	printk("APOLLO_DOMU virtio_complete id=%u requests=%u irq_count=%u used=%u bytes=%u crc32=%08x\n",
	       d->id, ++d->requests, d->irqs, d->next, len, crc);
	return 0;
}

static void mask_devices(void)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(devices); ++i) {
		irq_disable(devices[i].irq);
	}
}

static int detach(bool reset)
{
	int rc;

	mask_devices();
	for (unsigned int i = 0; i < ARRAY_SIZE(devices); ++i) {
		if (reset && devices[i].identified) {
			rc = reset_device(&devices[i]);
			if (rc) {
				return rc;
			}
			devices[i].identified = false;
		}
	}
	return grant_revoke_all();
}

static int attach(const struct backend_info *b)
{
	int rc = grant_open();

	if (rc) {
		return rc;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(devices); ++i) {
		devices[i].identified = false;
		rc = probe(&devices[i], b->domid);
		if (rc) {
			return rc;
		}
	}
	return 0;
}

static void shutdown_guest(unsigned int reason)
{
	struct sched_shutdown request = { .reason = reason };
	int rc;
#ifdef CONFIG_APOLLO_RT_UART2
	static int last_uart_error;
	rc = apollo_uart2_quiesce();
	if (rc) {
		if (rc != last_uart_error) {
			printk("APOLLO_DOMU uart2_quiesce_error rc=%d\n", rc);
			last_uart_error = rc;
		}
		return;
	}
#endif
	rc = xs_consume_shutdown(self, reason);

	if (!rc) {
		printk("APOLLO_DOMU shutdown domid=%u reason=%s\n", self,
		       reason == SHUTDOWN_reboot ? "reboot" : "poweroff");
		rc = HYPERVISOR_sched_op(SCHEDOP_shutdown, &request);
		if (rc) {
			printk("APOLLO_DOMU shutdown_error rc=%d\n", rc);
		}
	}
}

static void fe_worker(void *arg, void *unused1, void *unused2)
{
	struct backend_info previous = {0}, last_ack = {0}, observed = {0}, current;
	bool active = false, needs_release = false;
	uint32_t published_window = 0;
	int last_rc = 0;
	int64_t next_io = 0;

	IRQ_CONNECT(DT_IRQN(DT_NODELABEL(rt_rng)), IRQ_DEFAULT_PRIORITY,
		    completion_isr, &devices[0], IRQ_TYPE_EDGE);
	IRQ_CONNECT(DT_IRQN(DT_NODELABEL(rt_block)), IRQ_DEFAULT_PRIORITY,
		    completion_isr, &devices[1], IRQ_TYPE_EDGE);
	mask_devices();
	for (unsigned int i = 0; i < ARRAY_SIZE(devices); ++i) {
		device_map(&devices[i].mmio, devices[i].ipa, 0x200, K_MEM_CACHE_NONE);
		k_sem_init(&devices[i].completion, 0, 1);
	}
	for (;;) {
		k_sleep(K_MSEC(250));
		current = (struct backend_info){0};
		unsigned int shutdown_reason = 0;
		bool shutdown = false;
		int rc = xs_connect();
		if (!rc) {
			uint32_t window = atomic_get(&completed_window);

			if (window != published_window &&
			    !xs_report_window(self, window, devices[0].requests, devices[1].requests)) {
				published_window = window;
			}
			shutdown = xs_shutdown_pending(self, &shutdown_reason) == 0;
			if (shutdown && !needs_release && (!previous.generation ||
			    (last_ack.generation == previous.generation && last_ack.domid == previous.domid))) {
				shutdown_guest(shutdown_reason);
				continue;
			}
			rc = xs_backend(self, &current);
		}
		if (rc != last_rc) {
			printk("APOLLO_DOMU virtio_store rc=%d\n", rc);
			last_rc = rc;
		}
		if (rc) {
			continue; /* No MMIO while the rendezvous cannot be verified. */
		}
		if (observed.domid != current.domid || observed.generation != current.generation ||
		    observed.ready != current.ready || observed.quiesce != current.quiesce ||
		    observed.reset_safe != current.reset_safe) {
			printk("APOLLO_DOMU backend peer=%u generation=%llu ready=%u quiesce=%u reset_safe=%u\n",
			       current.domid, (unsigned long long)current.generation, current.ready,
			       current.quiesce, current.reset_safe);
			observed = current;
		}
		bool same = previous.generation == current.generation && previous.domid == current.domid;
		if (needs_release && (!same || !current.ready || !active || shutdown)) {
			active = false;
			rc = detach(same && current.reset_safe && (current.quiesce || shutdown));
			if (rc) {
				continue;
			}
			needs_release = false;
		}
		if ((current.quiesce || shutdown) && (last_ack.generation != current.generation ||
				       last_ack.domid != current.domid)) {
			/* A ready withdrawal may precede the explicit closing token. */
			if (same && detach(current.reset_safe)) {
				continue;
			}
			rc = xs_quiesced(self, current.generation);
			if (!rc) {
				last_ack = current;
				printk("APOLLO_DOMU virtio_quiesced peer=%u generation=%llu\n",
				       current.domid, (unsigned long long)current.generation);
			}
		}
		if (shutdown) {
			if (last_ack.generation == current.generation && last_ack.domid == current.domid) {
				shutdown_guest(shutdown_reason);
			}
			continue;
		}
		if (!current.ready) {
			continue;
		}
		if (!same) {
			previous = current;
			needs_release = true;
			rc = attach(&current);
			active = rc == 0;
			printk("APOLLO_DOMU virtio_attach peer=%u generation=%llu rc=%d\n",
			       current.domid, (unsigned long long)current.generation, rc);
		}
		if (!active || k_uptime_get() < next_io) {
			continue;
		}
		for (unsigned int i = 0; i < ARRAY_SIZE(devices); ++i) {
			rc = submit(&devices[i]);
			if (rc) {
				printk("APOLLO_DOMU virtio_error id=%u peer=%u rc=%d\n",
				       devices[i].id, previous.domid, rc);
				active = false;
				mask_devices();
				break;
			}
		}
		next_io = k_uptime_get() + 2000;
	}
}

K_THREAD_DEFINE(fe_thread, 6144, fe_worker, NULL, NULL, NULL, 8, 0, SYS_FOREVER_MS);

void apollo_virtio_start(uint16_t domid)
{
	self = domid;
	k_thread_start(fe_thread);
}
