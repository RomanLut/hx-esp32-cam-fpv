/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * The MT7612U's async rings: src/mt76usb's shared ring (RX on EP 4 IN, TX on
 * EP 4 OUT, one event thread) with this backend's RX parser plugged in. The
 * ring's design notes - why TX transfers carry no timeout, the stop ordering,
 * leak-rather-than-free - are in src/mt76usb/ring.cpp.
 */
#include <stdlib.h>
#include <string.h>
#include "internal.h"

static_assert(sizeof(struct mt7612u_rx_info) <= MT76USB_RX_INFO_MAX,
              "mt7612u_rx_info must fit the ring's per-frame info buffer");
/* Neither TX builder may outgrow a ring slot (see MT_TX_BUFSZ). */
static_assert(MT_TX_BUFSZ == MT76USB_TX_BUFSZ, "TX ceiling is the ring slot");

/* Runs under the ring lock (see mt76usb_rx_ops): the parser takes no ring
 * lock and reports an invalid PHY by its return value. Frames above the
 * MAC's MT_MAX_LEN_CFG ceiling never reach here - the MAC discards them
 * before USB (mt7612u_caps.max_mpdu_rx) - so rx_dropped counts a short or
 * malformed transfer, not an oversize frame. */
static int rx_parse(struct mt76usb_dev *d, uint8_t *buf, int n,
                    const uint8_t **frame, void *info)
{
	return mt_rx_parse(static_cast<struct mt7612u_dev *>(d), buf, n, frame,
	                   static_cast<struct mt7612u_rx_info *>(info));
}

/* Outside the ring lock: a callback is allowed to transmit, and the TX
 * submit takes that lock. */
static void rx_deliver(mt76usb_fn cb, void *user, const uint8_t *frame,
                       size_t len, const void *info)
{
	reinterpret_cast<mt7612u_rx_cb>(cb)(
		user, frame, len, static_cast<const struct mt7612u_rx_info *>(info));
}

const struct mt76usb_rx_ops mt_rx_ops = { rx_parse, rx_deliver };

/* The TX ring always; the RX ring when cb is set. */
int mt_async_start(struct mt7612u_dev *d, mt7612u_rx_cb cb, void *user)
{
	return mt76usb_ring_start(d, &mt_rx_ops, reinterpret_cast<mt76usb_fn>(cb),
	                          user, 1);
}

int mt_async_stop(struct mt7612u_dev *d)
{
	return mt76usb_ring_stop(d);
}

/* See mt76usb_ring_tx_submit. The caller must not run a send concurrently
 * with a ring stop. */
int mt_async_tx_submit(struct mt7612u_dev *d, const uint8_t *buf, int len,
                       int nframes)
{
	return mt76usb_ring_tx_submit(d, buf, len, nframes);
}

void mt_async_stats(struct mt7612u_dev *d, struct mt_async_stats *out)
{
	struct mt76usb_ring_stats st;

	mt76usb_ring_stats(d, &st);
	memset(out, 0, sizeof *out);
	out->tx_submitted = st.tx_submitted;
	out->tx_done      = st.tx_done;
	out->tx_err       = st.tx_err;
	out->rx_frames    = st.rx_frames;
	out->rx_err       = st.rx_err;
	out->rx_invalid   = st.rx_invalid;
	out->rx_dropped   = st.rx_dropped;
	out->tx_inflight  = st.tx_inflight;
}

int mt7612u_rx_start(struct mt7612u_dev *d, mt7612u_rx_cb cb, void *user)
{
	if (!cb) return -1;
	return mt_async_start(d, cb, user);
}

int mt7612u_rx_quiesce(struct mt7612u_dev *d)
{
	if (!d) return -1;
	mt_mac_rx_disable(d);
	return 0;
}

int mt7612u_rx_stop(struct mt7612u_dev *d)
{
	/* Callers that want the receiver silenced BEFORE the drain disappears
	 * call mt7612u_rx_quiesce() first; see its contract. Not folded in here
	 * because bringup's gates already quiesce explicitly at each of their own
	 * teardown points, and doing it twice would hide which one did it. From
	 * the RX callback the stop refuses and the ring keeps running. */
	return mt_async_stop(d) == MT76USB_RING_STOP_REFUSED ? -1 : 0;
}

/* A frame whose rate word named no valid PHY, read by the synchronous path
 * (mt_rx_one). Counted into the ring when one is running; usually there is
 * none, and that path prints every frame. The ring's own completion counts
 * in rx_done, under the lock it already holds. */
void mt_async_note_invalid(struct mt7612u_dev *d)
{
	mt76usb_ring_note_invalid(d);
}

uint64_t mt7612u_tx_wire_failed(struct mt7612u_dev *d)
{
	return d ? d->tx_wire_failed.load(std::memory_order_relaxed) : 0;
}

/* Public form of the snapshot above. */
void mt7612u_get_stats(struct mt7612u_dev *d, struct mt7612u_stats *out)
{
	struct mt_async_stats st;

	mt_async_stats(d, &st);
	out->tx_submitted = st.tx_submitted;
	out->tx_done      = st.tx_done;
	out->tx_err       = st.tx_err;
	out->rx_frames    = st.rx_frames;
	out->rx_err       = st.rx_err;
	out->rx_invalid   = st.rx_invalid;
	out->rx_dropped   = st.rx_dropped;
}
