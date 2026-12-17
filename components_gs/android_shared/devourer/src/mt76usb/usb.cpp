/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * The synchronous half of the shared MediaTek USB transport: what mt76/usb.c's
 * vendor-request plumbing is to the kernel drivers. The wire encoding is
 * mt76's (verified against usbmon on both backends).
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <new>
#include "mt76usb.h"

/* mt76's MT_VEND_REQ_TOUT_MS / MT_VEND_REQ_MAX_RETRY. Their product is the
 * worst-case cost of one register access. */
#define CTRL_TIMEOUT_MS 300
#define VEND_RETRIES 10

/* Diagnostics through the backend's sink; plain stderr for a device that has
 * none (a test that builds one by hand). */
#define DIAG(d, lvl, ...)                                                   \
	do {                                                                \
		if ((d) && (d)->diag)                                       \
			(d)->diag(lvl, __VA_ARGS__);                        \
		else                                                        \
			mt76usb_stderr(lvl, __VA_ARGS__);                   \
	} while (0)

static void mt76usb_stderr(char level, const char *fmt, ...)
#if defined(__GNUC__)
	__attribute__((format(printf, 2, 3)))
#endif
	;
static void mt76usb_stderr(char level, const char *fmt, ...)
{
	char msg[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	fprintf(stderr, "devourer [%c] mt76usb: %s\n", level, msg);
	fflush(stderr);
}

void mt76usb_usleep(unsigned us)
{
	/* libstdc++ retries sleep_for on EINTR, so a signal does not cut a
	 * hardware settle short - which is what every caller wants. */
	std::this_thread::sleep_for(std::chrono::microseconds(us));
}

static uint64_t now_us(void)
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
	           std::chrono::steady_clock::now().time_since_epoch()).count();
}

/*
 * Synchronous transfers, built on libusb's async API.
 *
 * libusb's own libusb_control_transfer()/libusb_bulk_transfer() are not used
 * because the ring runs a second event thread on the same context. libusb's
 * sync layer decides a transfer is over by reading its completion flag with no
 * synchronisation against the thread that set it; on the path where
 * handle_events returns early for an expired timeout nothing orders the event
 * thread's last touch of the transfer before the caller's
 * libusb_free_transfer(), which destroys the transfer's mutex.
 * ThreadSanitizer reports it against real hardware whenever a register access
 * runs while the RX ring is up.
 *
 * So: submit through the async API and wait on our own flag with
 * acquire/release semantics. While waiting, this thread pumps events itself
 * when no one else is, or parks as an event waiter when the ring's thread
 * holds the events lock.
 *
 * A transfer that has not completed is never freed, and its callback never
 * outlives its state: the transfer, its buffer and the completion word live
 * in one heap sync_xfer that the LAST of the two parties to arrive frees.
 * Past the transfer's own timeout plus a margin the waiter cancels it; if
 * even the cancellation does not come back it hands ownership to the callback
 * (state ABANDONED), returns, and marks the device stranded.
 *
 * An abandoned transfer's callback may run after the device is gone - its
 * owner may close and free the device on the strength of the stranded flag.
 * So the callback frees an abandoned transfer WITHOUT the device: it never
 * returns it to the pool and never reads x->d.
 */
namespace {
enum { XFER_PENDING = 0, XFER_DONE = 1, XFER_ABANDONED = 2 };

struct sync_xfer {
	std::atomic<int> state{XFER_PENDING};
	struct mt76usb_dev *d = nullptr;
	struct libusb_transfer *t = nullptr;
	unsigned char *buf = nullptr;   /* heap copy the transfer reads/writes */
};

/* Free a completed transfer back to the device pool, if there is room.
 * Caller-side only: the device must be live. */
void sync_xfer_free(struct sync_xfer *x)
{
	free(x->buf);
	bool pooled = false;
	{
		std::lock_guard<std::mutex> lk(x->d->sync_pool_mu);
		if (x->d->sync_pool_n < MT76USB_SYNC_POOL) {
			x->d->sync_pool[x->d->sync_pool_n++] = x->t;
			pooled = true;
		}
	}
	if (!pooled)
		libusb_free_transfer(x->t);
	delete x;
}

/* Free an abandoned transfer from its own callback. Touches nothing of the
 * device, which may already be freed. libusb allows freeing a transfer from
 * its callback. */
void sync_xfer_free_orphan(struct sync_xfer *x)
{
	free(x->buf);
	libusb_free_transfer(x->t);
	delete x;
}

void LIBUSB_CALL sync_done(struct libusb_transfer *t)
{
	auto *x = static_cast<struct sync_xfer *>(t->user_data);
	/* Release: everything libusb did with the transfer on this thread is
	 * ordered before the waiter's acquire load. If the waiter has already
	 * given up, this callback is the last party and frees. */
	if (x->state.exchange(XFER_DONE, std::memory_order_acq_rel) ==
	    XFER_ABANDONED)
		sync_xfer_free_orphan(x);
}

int status_to_rc(enum libusb_transfer_status st)
{
	switch (st) {
	case LIBUSB_TRANSFER_COMPLETED: return 0;
	case LIBUSB_TRANSFER_TIMED_OUT: return LIBUSB_ERROR_TIMEOUT;
	case LIBUSB_TRANSFER_STALL:     return LIBUSB_ERROR_PIPE;
	case LIBUSB_TRANSFER_NO_DEVICE: return LIBUSB_ERROR_NO_DEVICE;
	case LIBUSB_TRANSFER_OVERFLOW:  return LIBUSB_ERROR_OVERFLOW;
	default:                        return LIBUSB_ERROR_IO;
	}
}

struct sync_xfer *sync_xfer_new(struct mt76usb_dev *d, size_t len)
{
	auto *x = new (std::nothrow) sync_xfer;
	if (!x)
		return nullptr;
	x->d = d;
	{
		std::lock_guard<std::mutex> lk(d->sync_pool_mu);
		if (d->sync_pool_n > 0)
			x->t = d->sync_pool[--d->sync_pool_n];
	}
	if (!x->t)
		x->t = libusb_alloc_transfer(0);
	x->buf = (unsigned char *)malloc(len ? len : 1);
	if (!x->t || !x->buf) {
		free(x->buf);
		libusb_free_transfer(x->t);
		delete x;
		return nullptr;
	}
	/* A pooled transfer keeps its last actual_length, and libusb writes the
	 * field only when a transfer completes - not when the submit fails, as it
	 * does once the device has left the bus. A stale length would make an IN
	 * read copy that many bytes from a smaller bounce buffer. */
	x->t->actual_length = 0;
	return x;
}

/* Submit x->t and wait. LIBUSB_ERROR_* or 0; on any return but
 * LIBUSB_ERROR_OTHER the transfer is complete and still the caller's (free it
 * with sync_xfer_free); LIBUSB_ERROR_OTHER means it was abandoned to its
 * callback and the caller owns nothing. */
int submit_and_wait(struct mt76usb_dev *d, struct sync_xfer *x,
                    unsigned timeout_ms)
{
	int rc = libusb_submit_transfer(x->t);
	if (rc)
		return rc;

	const auto cancel_at = std::chrono::steady_clock::now() +
	                       std::chrono::milliseconds(timeout_ms) +
	                       std::chrono::seconds(2);
	const auto give_up_at = cancel_at + std::chrono::seconds(2);
	bool cancelled = false;

	while (x->state.load(std::memory_order_acquire) != XFER_DONE) {
		struct timeval tv = { 0, 20000 };
		int r = libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
		if (r < 0 && r != LIBUSB_ERROR_INTERRUPTED)
			mt76usb_usleep(1000);   /* a dead context: don't spin */
		const auto now = std::chrono::steady_clock::now();
		if (!cancelled && now > cancel_at) {
			libusb_cancel_transfer(x->t);
			cancelled = true;
		} else if (cancelled && now > give_up_at) {
			DIAG(d, 'E', "transfer on ep %02x never completed after "
			     "cancel: abandoning it to its callback and "
			     "stranding the device", x->t->endpoint);
			d->transfers_stranded = 1;
			/* The callback may have landed between the loop test and
			 * here; then WE are the last party and free. */
			if (x->state.exchange(XFER_ABANDONED,
			                      std::memory_order_acq_rel) == XFER_DONE)
				sync_xfer_free(x);
			return LIBUSB_ERROR_OTHER;
		}
	}
	return status_to_rc(x->t->status);
}

/* libusb_control_transfer() over submit_and_wait(): data bytes or an error. */
int sync_control(struct mt76usb_dev *d, uint8_t type, uint8_t req,
                 uint16_t val, uint16_t idx, unsigned char *data,
                 uint16_t len, unsigned timeout_ms)
{
	const bool out = (type & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_OUT;
	struct sync_xfer *x = sync_xfer_new(d, LIBUSB_CONTROL_SETUP_SIZE + len);
	if (!x)
		return LIBUSB_ERROR_NO_MEM;
	libusb_fill_control_setup(x->buf, type, req, val, idx, len);
	if (out && len)
		memcpy(x->buf + LIBUSB_CONTROL_SETUP_SIZE, data, len);
	libusb_fill_control_transfer(x->t, d->h, x->buf, sync_done, x,
	                             timeout_ms);
	x->t->flags = 0;

	int rc = submit_and_wait(d, x, timeout_ms);
	if (rc == LIBUSB_ERROR_OTHER)
		return rc;
	if (rc == 0) {
		rc = x->t->actual_length;
		if (!out && rc > 0)
			memcpy(data, x->buf + LIBUSB_CONTROL_SETUP_SIZE, (size_t)rc);
	}
	sync_xfer_free(x);
	return rc;
}

/* libusb_bulk_transfer() over submit_and_wait(). The caller's buffer is
 * copied both ways so that an abandoned transfer holds no pointer into it. */
int sync_bulk(struct mt76usb_dev *d, uint8_t ep, unsigned char *buf, int len,
              int *xfered, unsigned timeout_ms)
{
	const bool in = (ep & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN;
	struct sync_xfer *x = sync_xfer_new(d, (size_t)len);
	if (!x)
		return LIBUSB_ERROR_NO_MEM;
	if (!in && len)
		memcpy(x->buf, buf, (size_t)len);
	libusb_fill_bulk_transfer(x->t, d->h, ep, x->buf, len, sync_done, x,
	                          timeout_ms);
	x->t->flags = 0;

	int rc = submit_and_wait(d, x, timeout_ms);
	if (rc == LIBUSB_ERROR_OTHER) {
		if (xfered) *xfered = 0;
		return rc;
	}
	const int n = x->t->actual_length;
	if (in && n > 0)
		memcpy(buf, x->buf, (size_t)n);
	if (xfered)
		*xfered = n;
	sync_xfer_free(x);
	return rc;
}
} /* namespace */

void mt76usb_state_init(struct mt76usb_dev *d)
{
	std::lock_guard<std::mutex> lk(d->sync_pool_mu);
	while (d->sync_pool_n < MT76USB_SYNC_POOL) {
		struct libusb_transfer *t = libusb_alloc_transfer(0);
		if (!t)
			break;
		d->sync_pool[d->sync_pool_n++] = t;
	}
}

void mt76usb_state_destroy(struct mt76usb_dev *d)
{
	std::lock_guard<std::mutex> lk(d->sync_pool_mu);
	while (d->sync_pool_n > 0)
		libusb_free_transfer(d->sync_pool[--d->sync_pool_n]);
}

int mt76usb_vendor_req(struct mt76usb_dev *d, uint8_t req, uint8_t type,
                       uint16_t val, uint16_t idx, void *buf, size_t len)
{
	int rc = LIBUSB_ERROR_OTHER;
	std::lock_guard<std::recursive_mutex> lk(d->io_lock);
	const int tries = d->ep0_tries > 0 ? d->ep0_tries : VEND_RETRIES;

	for (int i = 0; i < tries; i++) {
		rc = d->io_hook
		   ? d->io_hook->ctrl(d->io_hook->user, type, req, val, idx,
		                      (uint8_t *)buf, (uint16_t)len)
		   : sync_control(d, type, req, val, idx, (unsigned char *)buf,
		                  (uint16_t)len, CTRL_TIMEOUT_MS);
		if (rc >= 0 || rc == LIBUSB_ERROR_NO_DEVICE)
			return rc;
		if (i + 1 < tries)
			mt76usb_usleep(5000);
	}
	if (!d->ep0_quiet)
		DIAG(d, 'E', "vendor req %02x idx %04x failed: %s", req, idx,
		     libusb_error_name(rc));
	return rc;
}

/* Address bits 31:30 select the space, exactly as mt76's __mt76u_rr/wr do. */
static uint8_t rd_req(uint32_t addr)
{
	if (addr & MT76USB_VEND_TYPE_EEPROM) return MT76USB_VEND_READ_EEPROM;
	if (addr & MT76USB_VEND_TYPE_CFG)    return MT76USB_VEND_READ_CFG;
	return MT76USB_VEND_MULTI_READ;
}

static uint8_t wr_req(uint32_t addr)
{
	if (addr & MT76USB_VEND_TYPE_CFG) return MT76USB_VEND_WRITE_CFG;
	return MT76USB_VEND_MULTI_WRITE;
}

int mt76usb_rr_chk(struct mt76usb_dev *d, uint32_t addr, uint32_t *val)
{
	uint8_t req = rd_req(addr), b[4] = { 0 };
	uint32_t a = addr & ~MT76USB_VEND_TYPE_MASK;

	if (mt76usb_vendor_req(d, req, MT76USB_REQ_IN, (uint16_t)(a >> 16),
	                       (uint16_t)a, b, sizeof b) != (int)sizeof b) {
		d->io_err++;
		return -1;
	}
	*val = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
	       ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
	return 0;
}

uint32_t mt76usb_rr(struct mt76usb_dev *d, uint32_t addr)
{
	uint32_t v;

	return mt76usb_rr_chk(d, addr, &v) ? ~0u : v;
}

void mt76usb_wr(struct mt76usb_dev *d, uint32_t addr, uint32_t val)
{
	uint8_t req = wr_req(addr), b[4];
	uint32_t a = addr & ~MT76USB_VEND_TYPE_MASK;

	b[0] = val & 0xff; b[1] = (val >> 8) & 0xff;
	b[2] = (val >> 16) & 0xff; b[3] = (val >> 24) & 0xff;
	if (mt76usb_vendor_req(d, req, MT76USB_REQ_OUT, (uint16_t)(a >> 16),
	                       (uint16_t)a, b, sizeof b) != (int)sizeof b)
		d->io_err++;

	/* Oracle-diff log: the shape decode.py renders from usbmon. */
	if (d->wrlog)
		fprintf(d->wrlog, "req=0x%02x addr=0x%04x data=%02x%02x%02x%02x\n",
		        req, (unsigned)(a & 0xffff), b[0], b[1], b[2], b[3]);
}

void mt76usb_io_clear(struct mt76usb_dev *d)                { d->io_err = 0; }
void mt76usb_io_restore(struct mt76usb_dev *d, unsigned v)  { d->io_err = v; }
unsigned mt76usb_io_errors(const struct mt76usb_dev *d)     { return d->io_err.load(); }

int mt76usb_wr_chk(struct mt76usb_dev *d, uint32_t addr, uint32_t val)
{
	unsigned before = d->io_err;

	mt76usb_wr(d, addr, val);
	return d->io_err == before ? 0 : -1;
}

/* A failed read MUST NOT be written back: rr's ~0u would turn the operation
 * into "set every bit", and the registers this is used on (MT_WLAN_FUN_CTRL,
 * MT_MAC_SYS_CTRL, the BBP AGC block) are exactly where that is destructive. */
int mt76usb_rmw(struct mt76usb_dev *d, uint32_t addr, uint32_t mask, uint32_t val)
{
	uint32_t cur;

	if (mt76usb_rr_chk(d, addr, &cur)) {
		DIAG(d, 'E', "rmw 0x%05x skipped: read failed",
		     addr & ~MT76USB_VEND_TYPE_MASK);
		return -1;
	}
	mt76usb_wr(d, addr, (cur & ~mask) | val);
	return 0;
}

/* The kernel's two poll loops share this: `reads` attempts, `gap_us` apart.
 * A failed read ends the poll (a register we cannot read is not going to
 * reach the value), and is reported. */
static int poll_reads(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                      uint32_t val, long reads, unsigned gap_us)
{
	for (long i = 0; i < reads; i++) {
		uint32_t cur;

		if (mt76usb_rr_chk(d, addr, &cur)) {
			DIAG(d, 'E', "poll 0x%05x aborted: read failed",
			     addr & ~MT76USB_VEND_TYPE_MASK);
			return 0;
		}
		if ((cur & mask) == val)
			return 1;
		if (i + 1 < reads)
			mt76usb_usleep(gap_us);
	}
	return 0;
}

int mt76usb_poll(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                 uint32_t val, int timeout)
{
	/* __mt76_poll: timeout /= 10; do { ... udelay(10); } while (timeout-- > 0) */
	return poll_reads(d, addr, mask, val,
	                  (long)(timeout < 0 ? 0 : timeout) / 10 + 1, 10);
}

int mt76usb_poll_msec(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                      uint32_t val, int timeout_ms)
{
	/* ____mt76_poll_msec(..., tick = 10): usleep_range(10 ms, 20 ms) */
	return poll_reads(d, addr, mask, val,
	                  (long)(timeout_ms < 0 ? 0 : timeout_ms) / 10 + 1, 10000);
}

int mt76usb_poll_deadline(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                          uint32_t val, int timeout_us)
{
	uint64_t deadline = now_us() + (uint64_t)(timeout_us < 0 ? 0 : timeout_us);

	for (;;) {
		uint32_t cur;

		if (mt76usb_rr_chk(d, addr, &cur)) {
			DIAG(d, 'E', "poll 0x%05x aborted: read failed",
			     addr & ~MT76USB_VEND_TYPE_MASK);
			return 0;
		}
		if ((cur & mask) == val)
			return 1;
		if (now_us() >= deadline)
			return 0;
		mt76usb_usleep(1000);
	}
}

void mt76usb_single_wr(struct mt76usb_dev *d, uint8_t req, uint16_t off, uint32_t val)
{
	if (mt76usb_vendor_req(d, req, MT76USB_REQ_OUT, (uint16_t)(val & 0xffff),
	                       off, NULL, 0) < 0)
		d->io_err++;
	if (mt76usb_vendor_req(d, req, MT76USB_REQ_OUT, (uint16_t)(val >> 16),
	                       (uint16_t)(off + 2), NULL, 0) < 0)
		d->io_err++;
}

void mt76usb_wr_copy(struct mt76usb_dev *d, uint32_t offset, const void *data, int len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint8_t buf[64];

	/* The hardware wants whole 32-bit words, but only `len` bytes belong to
	 * the caller: round the TRANSFER up and zero-fill the tail. */
	for (int i = 0; i < len; ) {
		int n = len - i, xfer;

		if (n > (int)sizeof buf) n = (int)sizeof buf;
		xfer = (n + 3) & ~3;
		memset(buf, 0, (size_t)xfer);
		memcpy(buf, p + i, (size_t)n);
		if (mt76usb_vendor_req(d, MT76USB_VEND_MULTI_WRITE, MT76USB_REQ_OUT,
		                       0, (uint16_t)(offset + i), buf,
		                       (size_t)xfer) < 0) {
			d->io_err++;
			return;
		}
		i += n;
	}
}

/* MAC_CSR0 reads 0 or ~0 until the core is alive. Both are legitimate
 * values, so this uses the checked read: a transport failure is a different
 * condition from "still coming up". */
int mt76usb_wait_for_mac(struct mt76usb_dev *d)
{
	for (int i = 0; i < 500; i++) {
		uint32_t v;

		if (!mt76usb_rr_chk(d, MT76USB_MAC_CSR0, &v) && v != 0 && v != ~0u)
			return 1;
		mt76usb_usleep(5000);
	}
	return 0;
}

int mt76usb_bulk(struct mt76usb_dev *d, uint8_t ep, void *buf, int len,
                 int *xfered, unsigned timeout_ms)
{
	int n = 0;
	int rc = d->io_hook
	       ? d->io_hook->bulk(d->io_hook->user, ep, (uint8_t *)buf, len, &n,
	                          timeout_ms)
	       : sync_bulk(d, ep, (unsigned char *)buf, len, &n, timeout_ms);
	if (xfered) *xfered = n;
	return rc;
}

int mt76usb_rx_entry_len(const uint8_t *buf, int n)
{
	const int min_len = MT76USB_DMA_HDR_LEN + MT76USB_RXWI_LEN +
	                    MT76USB_FCE_INFO_LEN;

	if (n < min_len)
		return -1;
	const int dma_len = (int)(buf[0] | (buf[1] << 8));
	if (!dma_len || dma_len + MT76USB_DMA_HDR_LEN > n || (dma_len & 3))
		return -1;
	return dma_len;
}

size_t mt76usb_rx_flush(struct mt76usb_dev *d, int *reads_left)
{
	uint8_t buf[MT76USB_RX_BUFSZ];
	size_t total = 0;
	int own = 64;
	int *left = reads_left ? reads_left : &own;

	while (*left > 0) {
		int n = 0;
		int rc = mt76usb_bulk(d, MT76USB_EP_IN_PKT_RX, buf, sizeof buf, &n, 10);

		(*left)--;
		/* Any error ends the drain, a timeout included: on one host a
		 * timed-out read of an idle EP 4 reports n == len with no data,
		 * so bytes moved is no reason to go on - continuing ran the whole
		 * 64-read budget, 0.64 s, on every flush. Nor is such a read
		 * counted: a read that really filled the buffer completes, so a
		 * timeout reporting a full one is that artefact. */
		if (n > 0 && !(rc == LIBUSB_ERROR_TIMEOUT && n == (int)sizeof buf))
			total += (size_t)n;
		if (rc || n == 0)
			break;
	}
	return total;
}
