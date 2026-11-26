/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <public/io/xs_wire.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/xen/events.h>
#include <zephyr/xen/generic.h>
#include <zephyr/xen/hvm.h>
#include <zephyr/xen/public/hvm/params.h>
#include <zephyr/xen/public/sched.h>
#include "console.h"
#include "xenstore.h"

#define XS_FIELD 160
#define XS_TIMEOUT_MS 500

static struct xenstore_domain_interface *ring;
static evtchn_port_t port;
static uint32_t request_id;
static bool reset_transactions;
static K_SEM_DEFINE(changed, 0, 1);

static void ring_event(void *arg)
{
	k_sem_give(&changed);
}

int xs_connect(void)
{
	uint64_t pfn, event;
	mm_reg_t address;
	int rc;

	if (!ring) {
		rc = hvm_get_parameter(HVM_PARAM_STORE_PFN, DOMID_SELF, &pfn);
		if (rc || !pfn || pfn > (UINTPTR_MAX >> XEN_PAGE_SHIFT)) {
			return rc ? rc : -ENODEV;
		}
		rc = hvm_get_parameter(HVM_PARAM_STORE_EVTCHN, DOMID_SELF, &event);
		if (rc || !event || event >= EVTCHN_2L_NR_CHANNELS) {
			return rc ? rc : -ENODEV;
		}
		rc = bind_event_channel(event, ring_event, NULL);
		if (rc) {
			return rc;
		}
		device_map(&address, pfn << XEN_PAGE_SHIFT, XEN_PAGE_SIZE, K_MEM_CACHE_WB);
		ring = (void *)address;
		port = event;
	}
	return __atomic_load_n(&ring->connection, __ATOMIC_ACQUIRE) == XENSTORE_CONNECTED ? 0 : -EAGAIN;
}

/* Each bounded request and reply fits one ring. Copy in two pieces across its wrap. */
static void ring_write(char *area, uint32_t position, const void *src, size_t count)
{
	size_t off = MASK_XENSTORE_IDX(position);
	size_t first = MIN(count, XENSTORE_RING_SIZE - off);

	memcpy(area + off, src, first);
	memcpy(area, (const char *)src + first, count - first);
}

static void ring_read(const char *area, uint32_t position, void *dst, size_t count)
{
	size_t off = MASK_XENSTORE_IDX(position);
	size_t first = MIN(count, XENSTORE_RING_SIZE - off);

	memcpy(dst, area + off, first);
	memcpy((char *)dst + first, area, count - first);
}

static int wait_change(int64_t deadline)
{
	int64_t left = deadline - k_uptime_get();

	if (left <= 0) {
		return -ETIMEDOUT;
	}
	k_sem_take(&changed, K_MSEC(MIN(left, 10)));
	return 0;
}

static int exchange(uint32_t type, uint32_t tx, const char *body, size_t length, char *out)
{
	struct xsd_sockmsg req = { .type = type, .tx_id = tx, .req_id = ++request_id, .len = length };
	struct xsd_sockmsg reply;
	int64_t deadline = k_uptime_get() + XS_TIMEOUT_MS;
	uint32_t prod, cons, used;
	int rc;

	if (length > XS_FIELD) {
		return -E2BIG;
	}
	for (;;) {
		prod = __atomic_load_n(&ring->req_prod, __ATOMIC_RELAXED);
		cons = __atomic_load_n(&ring->req_cons, __ATOMIC_ACQUIRE);
		used = prod - cons;
		if (used > XENSTORE_RING_SIZE) {
			return -EPROTO;
		}
		if (XENSTORE_RING_SIZE - used >= sizeof(req) + length) {
			break;
		}
		rc = wait_change(deadline);
		if (rc) {
			return rc;
		}
	}
	ring_write(ring->req, prod, &req, sizeof(req));
	ring_write(ring->req, prod + sizeof(req), body, length);
	__atomic_store_n(&ring->req_prod, prod + sizeof(req) + length, __ATOMIC_RELEASE);
	notify_evtchn(port);
	for (;;) {
		prod = __atomic_load_n(&ring->rsp_prod, __ATOMIC_ACQUIRE);
		cons = __atomic_load_n(&ring->rsp_cons, __ATOMIC_RELAXED);
		used = prod - cons;
		if (used > XENSTORE_RING_SIZE) {
			return -EPROTO;
		}
		if (used >= sizeof(reply)) {
			ring_read(ring->rsp, cons, &reply, sizeof(reply));
			if (reply.len >= XS_FIELD) {
				return -EPROTO;
			}
			if (used >= sizeof(reply) + reply.len) {
				ring_read(ring->rsp, cons + sizeof(reply), out, reply.len);
				out[reply.len] = '\0';
				__atomic_store_n(&ring->rsp_cons, cons + sizeof(reply) + reply.len,
						 __ATOMIC_RELEASE);
				notify_evtchn(port);
				if (reply.req_id != req.req_id) {
					continue; /* Late response to a timed-out request. */
				}
				if (reply.type == XS_ERROR) {
					return !strcmp(out, "ENOENT") ? -ENOENT :
					       !strcmp(out, "EAGAIN") ? -EAGAIN : -EIO;
				}
				return reply.type == type && reply.tx_id == tx ? 0 : -EPROTO;
			}
		}
		rc = wait_change(deadline);
		if (rc) {
			return rc;
		}
	}
}

static int decimal(const char *s, uint64_t *value)
{
	uint64_t result = 0;

	if (!*s) {
		return -EINVAL;
	}
	for (; *s; ++s) {
		unsigned int digit = (unsigned char)*s - '0';

		if (digit > 9 || result > (UINT64_MAX - digit) / 10) {
			return -ERANGE;
		}
		result = result * 10 + digit;
	}
	*value = result;
	return 0;
}

static int read_value(uint32_t tx, const char *base, const char *leaf, char *out)
{
	char path[XS_FIELD];
	int length = snprintf(path, sizeof(path), "%s/%s", base, leaf);

	if (length < 0 || length >= sizeof(path)) {
		return -E2BIG;
	}
	return exchange(XS_READ, tx, path, length + 1, out);
}

static int read_number(uint32_t tx, const char *base, const char *leaf, uint64_t *n)
{
	char value[XS_FIELD];
	int rc = read_value(tx, base, leaf, value);

	return rc ? rc : decimal(value, n);
}

static int scan_devices(uint32_t tx, uint16_t self, struct backend_info *b)
{
	char frontend[76], backend[XS_FIELD], expected[100], service[68];
	uint64_t id, frontend_id, state, ready, quiesce;
	bool connected = true, closing = true, closed = true;
	int rc;

	for (unsigned int i = 0; i < 2; ++i) {
		snprintf(frontend, sizeof(frontend), "/local/domain/%u/device/virtio/%u", self, i);
		rc = read_number(tx, frontend, "backend-id", &id);
		if (rc) {
			return rc;
		}
		if (id >= DOMID_FIRST_RESERVED || id == self || (i && id != b->domid)) {
			return -EINVAL;
		}
		b->domid = id;
		snprintf(expected, sizeof(expected), "/local/domain/%u/backend/virtio/%u/%u",
			 b->domid, self, i);
		rc = read_value(tx, frontend, "backend", backend);
		if (rc || strcmp(backend, expected)) {
			return rc ? rc : -EPROTO;
		}
		rc = read_number(tx, backend, "state", &state);
		if (rc) {
			return rc;
		}
		connected &= state == 4; /* XenbusStateConnected */
		closing &= state == 5;   /* XenbusStateClosing, QEMU still serving. */
		closed &= state == 6;    /* XenbusStateClosed, no MMIO responder. */
	}
	snprintf(service, sizeof(service), "/local/domain/%u/apollo/virtio", b->domid);
	rc = read_number(tx, service, "frontend-id", &frontend_id);
	if (rc || frontend_id != self) {
		return rc ? rc : -EINVAL;
	}
	rc = read_number(tx, service, "generation", &b->generation);
	if (rc || !b->generation) {
		return rc ? rc : -EINVAL;
	}
	rc = read_number(tx, service, "ready", &ready);
	if (rc && rc != -ENOENT && rc != -EINVAL) {
		return rc;
	}
	b->ready = !rc && connected && ready == b->generation;
	rc = read_number(tx, service, "quiesce", &quiesce);
	if (rc && rc != -ENOENT && rc != -EINVAL) {
		return rc;
	}
	b->quiesce = !rc && (closing || closed) && !b->ready && quiesce == b->generation;
	b->reset_safe = b->ready || (b->quiesce && closing);
	return 0;
}

static int transaction_start(uint32_t *tx)
{
	char value[XS_FIELD];
	uint64_t id;
	int rc;

	/* This guest has one XenStore client and owns no watches. The standard
	 * reset operation also releases any transaction whose reply was lost.
	 */
	if (reset_transactions) {
		rc = exchange(XS_RESET_WATCHES, 0, "", 1, value);
		if (rc) {
			return rc;
		}
		reset_transactions = false;
	}
	rc = exchange(XS_TRANSACTION_START, 0, "", 1, value);
	if (rc) {
		reset_transactions = rc == -ETIMEDOUT;
		return rc;
	}
	rc = decimal(value, &id);
	if (rc || !id || id > UINT32_MAX) {
		reset_transactions = true;
		return -EPROTO;
	}
	*tx = id;
	return 0;
}

static int transaction_end(uint32_t tx, int rc)
{
	char value[XS_FIELD];
	int end = exchange(XS_TRANSACTION_END, tx, rc ? "F" : "T", 2, value);

	if (end == -ETIMEDOUT) {
		reset_transactions = true;
	}
	return rc ? rc : end;
}

int xs_backend(uint16_t self, struct backend_info *b)
{
	uint32_t tx;
	int rc = transaction_start(&tx);

	if (rc) {
		return rc;
	}
	return transaction_end(tx, scan_devices(tx, self, b));
}

static int read_shutdown(uint32_t tx, uint16_t self, unsigned int *reason, char *path)
{
	char value[XS_FIELD];
	int len = snprintf(path, XS_FIELD, "/local/domain/%u/control/shutdown", self) + 1;
	int rc = exchange(XS_READ, tx, path, len, value);

	if (rc) {
		return rc;
	}
	if (!strcmp(value, "poweroff")) {
		*reason = SHUTDOWN_poweroff;
	} else if (!strcmp(value, "reboot")) {
		*reason = SHUTDOWN_reboot;
	} else {
		return -ENOENT;
	}
	return 0;
}

int xs_shutdown_pending(uint16_t self, unsigned int *reason)
{
	char path[XS_FIELD];

	return read_shutdown(0, self, reason, path);
}

int xs_consume_shutdown(uint16_t self, unsigned int reason)
{
	char path[XS_FIELD], value[XS_FIELD];
	unsigned int pending;
	uint32_t tx;
	int rc = transaction_start(&tx);

	if (rc) {
		return rc;
	}
	rc = read_shutdown(tx, self, &pending, path);
	if (!rc) {
		rc = pending == reason ? exchange(XS_WRITE, tx, path, strlen(path) + 1, value) : -EAGAIN;
	}
	return transaction_end(tx, rc);
}

int xs_report_window(uint16_t self, uint32_t window, uint32_t rng, uint32_t block)
{
	char payload[XS_FIELD], value[XS_FIELD];
	int pos = snprintf(payload, sizeof(payload), "/local/domain/%u/data/apollo/ready", self) + 1;
	int len = snprintf(payload + pos, sizeof(payload) - pos,
			   "domid=%u window=%u rng=%u block=%u pv_dropped=%u",
			   self, window, rng, block, apollo_console_dropped());

	return exchange(XS_WRITE, 0, payload, pos + len, value);
}

int xs_quiesced(uint16_t self, uint64_t generation)
{
	char payload[XS_FIELD], value[XS_FIELD];

	for (unsigned int i = 0; i < 2; ++i) {
		int pos = snprintf(payload, sizeof(payload), "/local/domain/%u/device/virtio/%u/quiesced",
				   self, i) + 1;
		int len = snprintf(payload + pos, sizeof(payload) - pos, "%llu",
				   (unsigned long long)generation);
		int rc = exchange(XS_WRITE, 0, payload, pos + len, value);

		if (rc) {
			return rc;
		}
	}
	return 0;
}
