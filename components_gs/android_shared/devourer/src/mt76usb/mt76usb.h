/* SPDX-License-Identifier: BSD-3-Clause-Clear */
#ifndef MT76USB_H
#define MT76USB_H

/*
 * The USB transport the MediaTek backends share: what mt76/usb.c is to the
 * kernel's mt76x0u and mt76x2u. src/mt7612u and src/mt76x0u each derive their
 * device from mt76usb_dev and keep their own chip code; everything here is
 * chip-independent:
 *
 *   usb.cpp   synchronous control and bulk transfers built on libusb's async
 *             API, the vendor-request register accessors (rr / wr / rmw /
 *             poll), the EP 4 drain;
 *   ring.cpp  the RX ring on EP 0x84, an optional TX ring on EP 0x04, and the
 *             event thread that drives them.
 *
 * Internal, C++ only. Each backend's public C ABI (include/<backend>/<backend>.h) is
 * unaffected. Nothing here is exported, and no symbol depends on which
 * backends are compiled in: both subtrees link these objects once.
 */

#if defined(__has_include)
#  if __has_include(<libusb.h>)
#    include <libusb.h>
#  else
#    include <libusb-1.0/libusb.h>
#  endif
#else
#  include <libusb-1.0/libusb.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

/* Vendor requests and register spaces (mt76's mt76_vendor_request and
 * MT_VEND_TYPE_*): the same values on every mt76 USB part. */
#define MT76USB_VEND_DEV_MODE      0x01
#define MT76USB_VEND_WRITE         0x02
#define MT76USB_VEND_MULTI_WRITE   0x06
#define MT76USB_VEND_MULTI_READ    0x07
#define MT76USB_VEND_READ_EEPROM   0x09
#define MT76USB_VEND_WRITE_FCE     0x42
#define MT76USB_VEND_WRITE_CFG     0x46
#define MT76USB_VEND_READ_CFG      0x47
#define MT76USB_VEND_TYPE_EEPROM   (1u << 31)
#define MT76USB_VEND_TYPE_CFG      (1u << 30)
#define MT76USB_VEND_TYPE_MASK     (MT76USB_VEND_TYPE_EEPROM | MT76USB_VEND_TYPE_CFG)

/* bmRequestType for a vendor request to the device. Each operand is cast to
 * uint8_t: they are three different libusb enum types, and C++20 deprecates a
 * bitwise operation between different enumeration types. */
#define MT76USB_REQ_IN  ((uint8_t)LIBUSB_ENDPOINT_IN  | (uint8_t)LIBUSB_REQUEST_TYPE_VENDOR | \
                         (uint8_t)LIBUSB_RECIPIENT_DEVICE)
#define MT76USB_REQ_OUT ((uint8_t)LIBUSB_ENDPOINT_OUT | (uint8_t)LIBUSB_REQUEST_TYPE_VENDOR | \
                         (uint8_t)LIBUSB_RECIPIENT_DEVICE)

#define MT76USB_EP_IN_PKT_RX  0x84  /* RX data (EP 4 IN) */
#define MT76USB_EP_OUT_AC_BE  0x04  /* TX data, AC_BE (EP 4 OUT) */

#define MT76USB_MAC_CSR0      0x1000

/* One RX transfer: [DMA header][RXWI][frame][FCE info]. */
#define MT76USB_DMA_HDR_LEN   4
#define MT76USB_RXWI_LEN      32
#define MT76USB_FCE_INFO_LEN  4

#define MT76USB_SYNC_POOL 4      /* pooled transfers for the sync helpers */
#define MT76USB_RX_RING   16
#define MT76USB_RX_BUFSZ  4096
#define MT76USB_TX_RING   16
/* One TX ring slot: a whole aggregated bulk-OUT transfer (mt7612u's
 * MT_USB_AGG_BUF, which checks itself against this at compile time). */
#define MT76USB_TX_BUFSZ  16384

/* mt76usb_dev::ep4_owner. */
#define MT76USB_EP4_NONE 0
#define MT76USB_EP4_RING 1
#define MT76USB_EP4_SYNC 2

/* What a parser returns for a frame whose rate word names an invalid PHY
 * (mt76's -EINVAL from mt76x02_mac_process_rate). Counted as invalid as well
 * as dropped. */
#define MT76USB_RX_INVALID (-2)

/* Test seam: when a device carries one, every EP0 vendor request and every
 * synchronous bulk transfer goes here instead of to libusb (the rings do not -
 * they are libusb's async API). Return values are libusb's: bytes transferred
 * / 0, or LIBUSB_ERROR_*. Production code never sets it. */
struct mt76usb_io_hook {
	int (*ctrl)(void *user, uint8_t type, uint8_t req, uint16_t val,
	            uint16_t idx, uint8_t *data, uint16_t len);
	int (*bulk)(void *user, uint8_t ep, uint8_t *buf, int len, int *xfered,
	            unsigned timeout_ms);
	void *user;
};

/* The backend's diagnostics: one formatted line at level T/D/I/W/E, through
 * the backend's own sink, so the shared code's messages carry the backend's
 * name. */
typedef void (*mt76usb_diag_fn)(char level, const char *fmt, ...);

struct mt76usb_ring;

struct mt76usb_dev {
	libusb_context       *ctx = nullptr;
	libusb_device_handle *h = nullptr;
	const struct mt76usb_io_hook *io_hook = nullptr;  /* tests only */
	mt76usb_diag_fn diag = nullptr;   /* NULL: plain stderr */

	/* One EP0 transfer at a time. Recursive: an MCU exchange holds it and
	 * nests register accesses, which take it again. A member, so it is
	 * constructed with the device and no open path can reach an
	 * uninitialised lock. */
	std::recursive_mutex io_lock;

	/* EP0 transfers that exhausted their retries; see mt76usb_io_clear().
	 * Atomic: the calibration tick bumps it on the caller's thread while a
	 * stats read on the event thread loads it. */
	std::atomic<unsigned> io_err{0};
	int ep0_quiet = 0;   /* an EP0 request that exhausts its tries is not logged */
	int ep0_tries = 0;   /* 0: the default retry count; else this many attempts */

	/* libusb still owns a transfer this device cancelled and could not get
	 * back. The handle and context must then outlive every free path: the
	 * owner leaks them, and no new ring may start on the same endpoints. */
	std::atomic<int> transfers_stranded{0};

	/* Who reads EP 4 IN: NONE, RING (the RX ring) or SYNC (a synchronous
	 * drainer). On the device, not the ring, because it outlives a ring
	 * teardown that an MCU wait may overlap. Every transition is a
	 * compare-exchange from the expected owner. RING is claimed under
	 * io_lock, so it cannot land between an MCU wait's owner check and its
	 * drain. */
	std::atomic<int> ep4_owner{MT76USB_EP4_NONE};

	/* Frames whose TX transfer was submitted and then did not complete -
	 * an upper bound on what may not have reached the chip. Per device, so
	 * it outlives a ring restart. Only the MT7612U transmits. */
	std::atomic<uint64_t> tx_wire_failed{0};

	/* libusb_transfer objects for the synchronous helpers, taken from here
	 * rather than allocated per call. Filled in mt76usb_state_init(), before
	 * any event thread exists, so the thread's first lock of a transfer's
	 * mutex is ordered after its initialisation by thread creation (a
	 * per-call allocation is ordered only through the kernel's URB handoff,
	 * which ThreadSanitizer cannot see). Empty pool = allocate fresh. */
	std::mutex sync_pool_mu;
	struct libusb_transfer *sync_pool[MT76USB_SYNC_POOL] = {};
	int sync_pool_n = 0;

	struct mt76usb_ring *a = nullptr;
	FILE *wrlog = nullptr;   /* oracle-diff log of EP0 register writes */
};

/* --- usb.cpp: lifecycle -------------------------------------------------- */
/* Fill the sync-transfer pool. Before any register I/O and any event thread. */
void     mt76usb_state_init(struct mt76usb_dev *d);
void     mt76usb_state_destroy(struct mt76usb_dev *d);
void     mt76usb_usleep(unsigned us);

/* --- usb.cpp: EP0 -------------------------------------------------------- */
/* One vendor request, retried (mt76's MT_VEND_REQ_MAX_RETRY of
 * MT_VEND_REQ_TOUT_MS each, or d->ep0_tries attempts). Bytes transferred or
 * a LIBUSB_ERROR_*. Does not count into io_err: the register helpers do. */
int      mt76usb_vendor_req(struct mt76usb_dev *d, uint8_t req, uint8_t type,
                            uint16_t val, uint16_t idx, void *buf, size_t len);
/* Checked read: 0 with *val filled, -1 on a transport failure (counted).
 * 0xffffffff is a real register value on these parts, so a failed read must
 * be told apart from a value. Bits 31:30 of addr select the space. */
int      mt76usb_rr_chk(struct mt76usb_dev *d, uint32_t addr, uint32_t *val);
/* ~0u on failure, which is still counted into io_err. */
uint32_t mt76usb_rr(struct mt76usb_dev *d, uint32_t addr);
void     mt76usb_wr(struct mt76usb_dev *d, uint32_t addr, uint32_t val);
/* -1 if the write failed (counted either way). */
int      mt76usb_wr_chk(struct mt76usb_dev *d, uint32_t addr, uint32_t val);
/* -1 without writing when the read half fails. */
int      mt76usb_rmw(struct mt76usb_dev *d, uint32_t addr, uint32_t mask, uint32_t val);
/* mt76's __mt76_poll: until (rr(addr) & mask) == val, at most timeout/10 + 1
 * reads 10 us apart - a READ budget, as the kernel's is, not a deadline; over
 * USB each read costs far more than the 10 us. 1 on success, 0 on timeout or
 * a failed read. */
int      mt76usb_poll(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                      uint32_t val, int timeout);
/* mt76's mt76_poll_msec: at most timeout_ms/10 + 1 reads, 10 ms apart. */
int      mt76usb_poll_msec(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                           uint32_t val, int timeout_ms);
/* A wall-clock deadline instead of a read budget, 1 ms between reads. What
 * the MT7612U backend's call sites were measured with; the MT76x0U's use the
 * two kernel forms above. */
int      mt76usb_poll_deadline(struct mt76usb_dev *d, uint32_t addr, uint32_t mask,
                               uint32_t val, int timeout_us);
/* mt76u_single_wr: two 16-bit halves at off and off + 2. */
void     mt76usb_single_wr(struct mt76usb_dev *d, uint8_t req, uint16_t off, uint32_t val);
/* mt76u_copy: MULTI_WRITE in batches, the transfer rounded up to whole words. */
void     mt76usb_wr_copy(struct mt76usb_dev *d, uint32_t offset, const void *data, int len);
/* mt76x02_wait_for_mac: MAC_CSR0 neither 0 nor ~0. 1 when alive. */
int      mt76usb_wait_for_mac(struct mt76usb_dev *d);

/* Register-I/O failures accumulate per device: writes stay best-effort at the
 * call site (a verbatim port of mt76's init sequence would otherwise thread a
 * status through hundreds of writes), and a sequence brackets itself with
 * mt76usb_io_clear() on entry and mt76usb_io_errors() on exit. restore puts
 * back a value sampled earlier, for a nested retry that must forgive only its
 * own failed attempt. */
void     mt76usb_io_clear(struct mt76usb_dev *d);
void     mt76usb_io_restore(struct mt76usb_dev *d, unsigned v);
unsigned mt76usb_io_errors(const struct mt76usb_dev *d);

/* --- usb.cpp: bulk ------------------------------------------------------- */
/* Synchronous bulk transfer. LIBUSB_ERROR_* or 0; *xfered on a timeout too. */
int      mt76usb_bulk(struct mt76usb_dev *d, uint8_t ep, void *buf, int len,
                      int *xfered, unsigned timeout_ms);
/* Drain EP 4 IN: reads until an empty read, any error (a timeout included),
 * or *reads_left reads (64 when reads_left is null), decrementing it per read.
 * Returns the bytes drained; a timed-out read reporting a full buffer is not
 * counted (on one host, libusb 1.0.30 on xhci, an idle endpoint reports that
 * on timeout with no data). */
size_t   mt76usb_rx_flush(struct mt76usb_dev *d, int *reads_left = nullptr);

/* mt76u_get_rx_entry_len: the DMA header's length word (the bytes after the
 * header: RXWI, frame and pad, not the FCE info), checked against the n bytes
 * the transfer delivered. -1 where the kernel drops the transfer: shorter than
 * header + RXWI + FCE info, a zero length, a length running past the
 * transfer, or one that is not a multiple of 4. Pure. */
int      mt76usb_rx_entry_len(const uint8_t *buf, int n);

/* --- ring.cpp ------------------------------------------------------------ */
typedef void (*mt76usb_fn)(void);

/* How a backend turns a completed EP 0x84 transfer into a frame. `parse` runs
 * on the event thread UNDER the ring lock, so it must take no ring lock and
 * count nothing; it returns the frame length, 0 when unusable, or
 * MT76USB_RX_INVALID. It writes at most MT76USB_RX_INFO_MAX bytes of
 * backend-defined metadata to `info`. `deliver` runs outside the lock and
 * calls the consumer's callback, which the ring stores type-erased as `cb`. */
#define MT76USB_RX_INFO_MAX 128
struct mt76usb_rx_ops {
	int  (*parse)(struct mt76usb_dev *d, uint8_t *buf, int n,
	              const uint8_t **frame, void *info);
	void (*deliver)(mt76usb_fn cb, void *user, const uint8_t *frame,
	                size_t len, const void *info);
};

struct mt76usb_ring;
/* Each slot names its own ring, not dev->a: if a teardown has to leak a ring
 * whose transfers are still in flight, their completions must keep touching
 * the leaked ring and never a replacement one. */
struct mt76usb_slot {
	struct mt76usb_dev *d; struct mt76usb_ring *a; int idx;
	int nframes;   /* TX: frames in the slot's transfer (an aggregate: >1) */
	int submitted; /* TX: submitted since the slot was last reserved */
};

struct mt76usb_ring {
	struct libusb_transfer *rx[MT76USB_RX_RING] = {};
	struct libusb_transfer *tx[MT76USB_TX_RING] = {};
	struct mt76usb_slot rx_slot[MT76USB_RX_RING] = {};
	struct mt76usb_slot tx_slot[MT76USB_TX_RING] = {};
	uint8_t rx_buf[MT76USB_RX_RING][MT76USB_RX_BUFSZ];
	/* MT76USB_TX_RING * MT76USB_TX_BUFSZ bytes, allocated only for a ring
	 * started with TX (256 KB a receive-only backend does not need). */
	uint8_t *tx_buf = nullptr;
	int     ntx = 0;                    /* 0: no TX ring */
	int     tx_busy[MT76USB_TX_RING] = {};
	/* Guards running, stopping, rx_active, tx_busy[], the in-flight counts,
	 * the slots' d / nframes / submitted and the counters - everything the
	 * event thread reads or writes alongside the caller.
	 * condition_variable_any waits on any BasicLockable, so every site keeps
	 * the plain lock()/unlock() shape. */
	std::mutex lock;
	std::condition_variable_any cv;
	std::thread evt;
	int evt_started = 0;
	int running = 0, rx_active = 0;
	/* Set before a stop's cancel pass: no TX transfer may be submitted after
	 * it, since one would miss the cancel. */
	int stopping = 0;
	int tx_inflight = 0, rx_inflight = 0;
	struct mt76usb_rx_ops ops = {};
	mt76usb_fn cb = nullptr;
	void *cb_user = nullptr;
	uint64_t tx_submitted = 0, tx_done_n = 0, tx_err = 0;
	uint64_t rx_frames = 0, rx_err = 0, rx_invalid = 0, rx_dropped = 0;
	int no_device = 0;   /* a transfer completed or resubmitted NO_DEVICE */
};

/* Start the event thread, the TX ring when with_tx, and the RX ring when
 * cb is non-NULL (claiming EP 4 for it). 0 on success, or a running ring;
 * -1 on failure (everything started is torn down again). */
int  mt76usb_ring_start(struct mt76usb_dev *d, const struct mt76usb_rx_ops *ops,
                        mt76usb_fn cb, void *user, int with_tx);
/* Cancel both rings, wait up to 2 s, join the event thread and free. If a
 * transfer does not come back the ring is leaked with its slots detached from
 * the device, d->transfers_stranded is set, and -1 is returned. 0 when there
 * was nothing to stop or it stopped cleanly.
 *
 * MT76USB_RING_STOP_REFUSED when called from the consumer's RX callback, on
 * whichever thread delivered it (the event thread, or one pumping events in a
 * synchronous transfer), or on the event thread: the wait could not finish
 * (the calling completion is itself in flight) and the event thread cannot
 * join itself. The ring is left running. */
#define MT76USB_RING_STOP_REFUSED (-2)
int  mt76usb_ring_stop(struct mt76usb_dev *d);
/* True on the ring's event thread, or inside this ring's RX callback on any
 * thread. */
int  mt76usb_ring_on_event_thread(const struct mt76usb_dev *d);
/* Hand a framed buffer of `nframes` frames to the TX ring. Blocks only while
 * every slot is in flight, and then at most 1 s. 0 on submit, -1 otherwise.
 * Must not run concurrently with mt76usb_ring_stop(). */
int  mt76usb_ring_tx_submit(struct mt76usb_dev *d, const uint8_t *buf, int len,
                            int nframes);
/* rx_active, read under the ring lock. 0 with no ring. */
int  mt76usb_ring_rx_active(struct mt76usb_dev *d);

struct mt76usb_ring_stats {
	uint64_t tx_submitted, tx_done, tx_err;
	uint64_t rx_frames, rx_err, rx_invalid, rx_dropped;
	int tx_inflight, rx_inflight, rx_active, no_device;
	int present;   /* 0: no ring (everything else is 0) */
};
/* A consistent snapshot under the ring lock. */
void mt76usb_ring_stats(struct mt76usb_dev *d, struct mt76usb_ring_stats *out);
/* Count a frame rejected for an invalid PHY by a synchronous reader. */
void mt76usb_ring_note_invalid(struct mt76usb_dev *d);

/* Test hooks: run the RX completion callback on a hand-filled transfer, and
 * build / free a ring that is not started (no thread, no transfers). Exist
 * only for the ring selftests; not API. */
void mt76usb_ring_rx_done_for_test(struct libusb_transfer *t);
struct mt76usb_ring *mt76usb_ring_new_for_test(const struct mt76usb_rx_ops *ops,
                                               mt76usb_fn cb, void *user);
void mt76usb_ring_free_for_test(struct mt76usb_ring *a);

#endif
