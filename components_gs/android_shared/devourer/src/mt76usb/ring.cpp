/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * The asynchronous half of the shared MediaTek USB transport: the RX ring on
 * EP 0x84, the optional TX ring on EP 0x04, and the event thread that drives
 * both. What mt76 gets from URBs and NAPI, here one std::thread calling
 * libusb_handle_events plus two pools of libusb_transfer.
 *
 * RX: MT76USB_RX_RING transfers permanently in flight. A completion is parsed
 * by the backend under the ring lock, handed to the consumer outside it, and
 * resubmitted at once, so the endpoint is never idle.
 *
 * TX (MT7612U only): a pool of MT76USB_TX_RING transfers with a free list.
 * Submitting does not wait for the wire; a submit blocks only when every slot
 * is in flight, and then at most MT76USB_TX_SLOT_WAIT_MS, so a stalled chip
 * turns into a refused submit the caller counts. A TX transfer has no timeout,
 * as mt76's URBs have none: with one, a chip that NAKs bulk OUT for longer
 * had libusb cancel frames it would have accepted a moment later (measured on
 * the MT7612U, docs/mt7612u.md). A stop cancels whatever is left.
 *
 * Teardown never frees a transfer libusb still owns. If one does not come
 * back after cancellation the whole ring is leaked with its slots detached
 * from the device, and the device is marked stranded so its owner leaks the
 * USB handle and context too.
 */
#include <stdlib.h>
#include <string.h>

#include "mt76usb.h"

#define MT76USB_TX_SLOT_WAIT_MS 1000

#define DIAG(d, lvl, ...)                                                   \
	do {                                                                \
		if ((d)->diag)                                              \
			(d)->diag(lvl, __VA_ARGS__);                        \
	} while (0)

/* Every field shared between the event thread and the caller lives under
 * a->lock. */
static int locked_get(struct mt76usb_ring *a, const int *field)
{
	std::lock_guard<std::mutex> lk(a->lock);
	return *field;
}

/* The rings whose RX callback is running on this thread, innermost first.
 * The ring's own event thread is not the only one that delivers: any thread
 * pumping the context's events (a register access in submit_and_wait while
 * the ring is up) runs rx_done, and the callback with it. A stop or close from
 * inside such a callback must be refused just as on the event thread - it
 * would wait on the completion that is calling it. A list, not one pointer:
 * a callback that pumps events itself can nest another ring's delivery. */
struct cb_frame {
	const struct mt76usb_ring *a;
	const struct cb_frame *outer;
};
static thread_local const struct cb_frame *tl_in_cb = nullptr;

static int in_callback_of(const struct mt76usb_ring *a)
{
	for (const struct cb_frame *f = tl_in_cb; f; f = f->outer)
		if (f->a == a)
			return 1;
	return 0;
}

/* Takes the ring, not the device: the thread must never read d->a, which a
 * stop clears while the thread may still be running. */
static void evt_thread(struct mt76usb_ring *a, libusb_context *ctx)
{
	struct timeval tv = { 0, 50000 };

	while (locked_get(a, &a->running))
		libusb_handle_events_timeout_completed(ctx, &tv, NULL);
}

static void LIBUSB_CALL rx_done(struct libusb_transfer *t)
{
	struct mt76usb_slot *s = (struct mt76usb_slot *)t->user_data;
	struct mt76usb_ring *a = s->a;
	int resubmit;

	if (t->status == LIBUSB_TRANSFER_COMPLETED) {
		alignas(alignof(max_align_t)) unsigned char info[MT76USB_RX_INFO_MAX];
		const uint8_t *frame = NULL;
		int len = 0;

		/* The parse reads the device, so it runs under the lock a
		 * stranding stop clears s->d under: either d is live for the
		 * whole parse, or it is NULL and nothing is touched but the
		 * leaked ring. The parser takes no ring lock itself; it reports
		 * an invalid PHY by its return value, counted here. */
		a->lock.lock();
		if (s->d && a->ops.parse) {
			len = a->ops.parse(s->d, t->buffer, t->actual_length,
			                   &frame, info);
			if (len == MT76USB_RX_INVALID)
				a->rx_invalid++;
			/* A frame the parser rejected is counted, so it is
			 * distinguishable from one never sent. */
			if (len <= 0)
				a->rx_dropped++;
			else
				a->rx_frames++;
		}
		a->lock.unlock();
		/* Outside the lock: a callback may call back in (transmit, read
		 * the stats), and both take this lock. */
		if (len > 0 && a->cb && a->ops.deliver) {
			const struct cb_frame f = { a, tl_in_cb };

			tl_in_cb = &f;
			a->ops.deliver(a->cb, a->cb_user, frame, (size_t)len, info);
			tl_in_cb = f.outer;
		}
	} else if (t->status != LIBUSB_TRANSFER_CANCELLED) {
		a->lock.lock();
		a->rx_err++;
		if (t->status == LIBUSB_TRANSFER_NO_DEVICE)
			a->no_device = 1;
		a->lock.unlock();
	}

	/* Decide and resubmit as one step under the lock: a stop clears
	 * rx_active under it before its cancel pass, so a resubmitted transfer
	 * is in flight for that pass to cancel, and one decided after it is not
	 * resubmitted at all. libusb holds the context's event lock across a
	 * completion, so this orders event lock -> a->lock; the other order
	 * never occurs (libusb_submit_transfer takes neither), so submitting
	 * under a->lock has no cycle. Not after NO_DEVICE: the adapter has left
	 * the bus, and the ring running dry is how the consumer learns it. */
	a->lock.lock();
	resubmit = a->rx_active && s->d && t->status != LIBUSB_TRANSFER_CANCELLED &&
	           t->status != LIBUSB_TRANSFER_NO_DEVICE;
	if (resubmit) {
		int src = libusb_submit_transfer(t);

		if (src == 0) {
			a->lock.unlock();
			return;
		}
		a->rx_err++;
		if (src == LIBUSB_ERROR_NO_DEVICE)
			a->no_device = 1;
	}
	/* Not resubmitted: this transfer is ours again. */
	a->rx_inflight--;
	a->cv.notify_all();
	a->lock.unlock();
}

void mt76usb_ring_rx_done_for_test(struct libusb_transfer *t)
{
	rx_done(t);
}

static void LIBUSB_CALL tx_done(struct libusb_transfer *t)
{
	struct mt76usb_slot *s = (struct mt76usb_slot *)t->user_data;
	struct mt76usb_ring *a = s->a;

	a->lock.lock();
	if (t->status == LIBUSB_TRANSFER_COMPLETED &&
	    t->actual_length == t->length) {
		a->tx_done_n++;
	} else {
		a->tx_err++;
		/* NULL once a stop has stranded this slot: the device may be
		 * freed by now, and the stop already counted these frames. */
		if (s->d)
			s->d->tx_wire_failed.fetch_add((uint64_t)s->nframes,
			                               std::memory_order_relaxed);
	}
	a->tx_busy[s->idx] = 0;
	a->tx_inflight--;
	a->cv.notify_all();
	a->lock.unlock();
}

/* Free a ring whose transfers are all back (or were never submitted). */
static void ring_free(struct mt76usb_ring *a)
{
	for (int i = 0; i < MT76USB_RX_RING; i++)
		if (a->rx[i]) libusb_free_transfer(a->rx[i]);
	for (int i = 0; i < MT76USB_TX_RING; i++)
		if (a->tx[i]) libusb_free_transfer(a->tx[i]);
	free(a->tx_buf);
	delete a;
}

int mt76usb_ring_start(struct mt76usb_dev *d, const struct mt76usb_rx_ops *ops,
                       mt76usb_fn cb, void *user, int with_tx)
{
	struct mt76usb_ring *a;

	if (d->transfers_stranded) {
		DIAG(d, 'E', "ring start refused: a previous ring's transfers are "
		     "still owned by libusb on these endpoints");
		return -1;
	}
	if (d->a) return 0;
	/* try/catch, not new(nothrow): nothrow covers the allocation function
	 * only, and these members allocate in their constructors
	 * (condition_variable_any holds a shared_ptr). Nothing may throw across
	 * the backends' extern "C" ABI. */
	try {
		a = new mt76usb_ring{};
	} catch (...) {
		return -1;
	}
	if (ops)
		a->ops = *ops;
	a->cb = cb;
	a->cb_user = user;
	d->a = a;

	if (with_tx) {
		a->tx_buf = (uint8_t *)malloc((size_t)MT76USB_TX_RING * MT76USB_TX_BUFSZ);
		if (!a->tx_buf)
			goto fail;
		a->ntx = MT76USB_TX_RING;
		for (int i = 0; i < a->ntx; i++) {
			a->tx_slot[i].d = d;
			a->tx_slot[i].a = a;
			a->tx_slot[i].idx = i;
			a->tx[i] = libusb_alloc_transfer(0);
			if (!a->tx[i]) goto fail;
		}
	}
	if (cb) {
		for (int i = 0; i < MT76USB_RX_RING; i++) {
			a->rx_slot[i].d = d;
			a->rx_slot[i].a = a;
			a->rx_slot[i].idx = i;
			a->rx[i] = libusb_alloc_transfer(0);
			if (!a->rx[i]) goto fail;
		}
	}

	a->running = 1;
	/* Catch-all: libstdc++ allocates the thread state with a throwing new,
	 * so an out-of-memory failure arrives as bad_alloc, not system_error. */
	try {
		a->evt = std::thread(evt_thread, a, d->ctx);
	} catch (...) {
		a->running = 0;
		goto fail;
	}
	a->evt_started = 1;

	if (cb) {
		/* Under io_lock: an MCU wait holds it across its owner check and
		 * EP 4 drain, so the claim cannot land in between. A synchronous
		 * drainer would share EP 4 with the ring, and its release would
		 * later let an MCU wait drain the ring's frames. */
		int owner = MT76USB_EP4_NONE;
		bool claimed;
		{
			std::lock_guard<std::recursive_mutex> lk(d->io_lock);
			claimed = d->ep4_owner.compare_exchange_strong(
				owner, MT76USB_EP4_RING);
		}
		if (!claimed) {
			DIAG(d, 'E', "RX ring not started: EP 0x84 already has a "
			     "reader (owner %d)", owner);
			goto fail;
		}
		a->lock.lock();
		a->rx_active = 1;
		a->lock.unlock();
		for (int i = 0; i < MT76USB_RX_RING; i++) {
			libusb_fill_bulk_transfer(a->rx[i], d->h, MT76USB_EP_IN_PKT_RX,
			                          a->rx_buf[i], MT76USB_RX_BUFSZ,
			                          rx_done, &a->rx_slot[i], 0);
			/* Counted in flight under the same lock as the submit, so a
			 * completion that lands at once cannot take the count below
			 * zero. */
			a->lock.lock();
			int rc = libusb_submit_transfer(a->rx[i]);
			if (rc == 0)
				a->rx_inflight++;
			a->lock.unlock();
			if (rc) {
				DIAG(d, 'E', "could not submit RX transfer %d: %s", i,
				     libusb_error_name(rc));
				goto fail;
			}
		}
		DIAG(d, 'I', "async: %d RX transfers in flight on EP 0x%02x%s",
		     MT76USB_RX_RING, MT76USB_EP_IN_PKT_RX,
		     a->ntx ? ", TX ring up" : "");
	} else {
		DIAG(d, 'I', "async: %d TX slots (RX ring not started)", a->ntx);
	}
	return 0;

fail:
	mt76usb_ring_stop(d);
	return -1;
}

int mt76usb_ring_on_event_thread(const struct mt76usb_dev *d)
{
	const struct mt76usb_ring *a = d->a;

	if (!a)
		return 0;
	return (a->evt_started && a->evt.get_id() == std::this_thread::get_id()) ||
	       in_callback_of(a);
}

int mt76usb_ring_stop(struct mt76usb_dev *d)
{
	struct mt76usb_ring *a = d->a;
	int stuck_tx, stuck_rx;

	if (!a) return 0;

	/* From the consumer's RX callback, on whichever thread delivered it: the
	 * completion that called it is itself in flight, so the wait below
	 * cannot finish, and on the event thread std::thread::join on itself
	 * throws - across the C callback boundary. Also refused on the event
	 * thread outside a callback. Leave the ring running. */
	if (mt76usb_ring_on_event_thread(d)) {
		DIAG(d, 'E', "ring stop refused: called from the RX callback "
		     "(or the event thread); stop the ring from another thread");
		return MT76USB_RING_STOP_REFUSED;
	}

	a->lock.lock();
	a->rx_active = 0;
	a->stopping = 1;
	a->lock.unlock();
	/* A submitter parked in the slot wait must leave now, not take a slot
	 * the cancel pass below frees and submit behind it. */
	a->cv.notify_all();

	/* Cancel both rings: a TX transfer left owned by libusb would make the
	 * wait below time out with it in flight. */
	for (int i = 0; i < MT76USB_RX_RING; i++)
		if (a->rx[i]) libusb_cancel_transfer(a->rx[i]);
	for (int i = 0; i < a->ntx; i++)
		if (a->tx[i]) libusb_cancel_transfer(a->tx[i]);

	/* The event thread is still running, so completions keep arriving. */
	a->lock.lock();
	for (int spins = 0; (a->tx_inflight || a->rx_inflight) && spins < 200; spins++)
		a->cv.wait_for(a->lock, std::chrono::milliseconds(10));
	stuck_tx = a->tx_inflight;
	stuck_rx = a->rx_inflight;
	a->running = 0;
	/* A stranded TX transfer's frames are counted as failed now, and every
	 * slot of a leaked ring lets go of the device: a completion, if one ever
	 * runs (another thread may pump a shared context), must not touch a
	 * device its owner is about to free. Only a SUBMITTED slot is counted:
	 * one reserved but not yet submitted is refused by its submitter. */
	if (stuck_tx || stuck_rx) {
		for (int i = 0; i < a->ntx; i++) {
			if (a->tx_busy[i] && a->tx_slot[i].submitted)
				d->tx_wire_failed.fetch_add(
					(uint64_t)a->tx_slot[i].nframes,
					std::memory_order_relaxed);
			a->tx_slot[i].d = NULL;
		}
		for (int i = 0; i < MT76USB_RX_RING; i++)
			a->rx_slot[i].d = NULL;
	}
	a->lock.unlock();
	/* Wake anyone parked in the TX slot wait: clearing `running` is what
	 * its guard tests, and without a notify a teardown that produced no
	 * completions would leave it blocked. */
	a->cv.notify_all();

	if (a->evt_started)
		a->evt.join();

	d->a = NULL;
	/* EP 4 is free again only when no RX transfer is left on it; a stranded
	 * one keeps the ring as owner for the rest of the device's life, so no
	 * MCU-wait drain reads underneath transfers libusb still holds. */
	if (!stuck_rx) {
		int ring = MT76USB_EP4_RING;
		d->ep4_owner.compare_exchange_strong(ring, MT76USB_EP4_NONE);
	}
	if (stuck_tx || stuck_rx) {
		d->transfers_stranded = 1;
		DIAG(d, 'E', "ring stop: %d TX and %d RX transfers still in flight "
		     "after 2 s - leaking the ring, and the USB handle with it, "
		     "rather than freeing memory libusb still owns", stuck_tx,
		     stuck_rx);
		return -1;
	}
	ring_free(a);
	return 0;
}

int mt76usb_ring_tx_submit(struct mt76usb_dev *d, const uint8_t *buf, int len,
                           int nframes)
{
	struct mt76usb_ring *a = d->a;
	int idx = -1, rc, stop_refused;
	const auto until = std::chrono::steady_clock::now() +
	                   std::chrono::milliseconds(MT76USB_TX_SLOT_WAIT_MS);

	if (!a || !a->ntx || len > MT76USB_TX_BUFSZ) return -1;

	a->lock.lock();
	for (;;) {
		/* A teardown must not leave a caller parked here forever. */
		if (!a->running || a->stopping) { a->lock.unlock(); return -1; }
		for (int i = 0; i < a->ntx; i++)
			if (!a->tx_busy[i]) { idx = i; break; }
		if (idx >= 0) break;
		/* Refuse on the deadline only after the scan above: a slot freed
		 * as the wait expired is still taken. */
		if (std::chrono::steady_clock::now() >= until) {
			a->lock.unlock();
			return -1;
		}
		a->cv.wait_until(a->lock, until);
	}
	a->tx_busy[idx] = 1;
	a->tx_slot[idx].nframes = nframes;
	a->tx_slot[idx].submitted = 0;
	a->tx_inflight++;
	a->lock.unlock();

	uint8_t *slot_buf = a->tx_buf + (size_t)idx * MT76USB_TX_BUFSZ;
	memcpy(slot_buf, buf, (size_t)len);
	libusb_fill_bulk_transfer(a->tx[idx], d->h, MT76USB_EP_OUT_AC_BE,
	                          slot_buf, len, tx_done, &a->tx_slot[idx], 0);

	/* Submitted under the lock, and only while no stop has begun: every
	 * transfer is either in flight for the stop's cancel pass or never
	 * submitted. Lock order: see rx_done. */
	a->lock.lock();
	stop_refused = a->stopping;
	rc = stop_refused ? LIBUSB_ERROR_INTERRUPTED
	                  : libusb_submit_transfer(a->tx[idx]);
	if (rc) {
		a->tx_busy[idx] = 0;
		a->tx_inflight--;
		if (!stop_refused)
			a->tx_err++;
		a->cv.notify_all();
	} else {
		a->tx_slot[idx].submitted = 1;
		a->tx_submitted++;
	}
	a->lock.unlock();
	return rc ? -1 : 0;
}

int mt76usb_ring_rx_active(struct mt76usb_dev *d)
{
	struct mt76usb_ring *a = d->a;

	return a ? locked_get(a, &a->rx_active) : 0;
}

void mt76usb_ring_stats(struct mt76usb_dev *d, struct mt76usb_ring_stats *out)
{
	struct mt76usb_ring *a = d->a;

	memset(out, 0, sizeof *out);
	if (!a) return;
	std::lock_guard<std::mutex> lk(a->lock);
	out->present      = 1;
	out->tx_submitted = a->tx_submitted;
	out->tx_done      = a->tx_done_n;
	out->tx_err       = a->tx_err;
	out->rx_frames    = a->rx_frames;
	out->rx_err       = a->rx_err;
	out->rx_invalid   = a->rx_invalid;
	out->rx_dropped   = a->rx_dropped;
	out->tx_inflight  = a->tx_inflight;
	out->rx_inflight  = a->rx_inflight;
	out->rx_active    = a->rx_active;
	out->no_device    = a->no_device;
}

void mt76usb_ring_note_invalid(struct mt76usb_dev *d)
{
	struct mt76usb_ring *a = d->a;

	if (!a) return;
	std::lock_guard<std::mutex> lk(a->lock);
	a->rx_invalid++;
}

struct mt76usb_ring *mt76usb_ring_new_for_test(const struct mt76usb_rx_ops *ops,
                                               mt76usb_fn cb, void *user)
{
	auto *a = new mt76usb_ring{};
	if (ops) a->ops = *ops;
	a->cb = cb;
	a->cb_user = user;
	return a;
}

void mt76usb_ring_free_for_test(struct mt76usb_ring *a)
{
	ring_free(a);
}
