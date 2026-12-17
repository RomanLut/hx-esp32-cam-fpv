/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * The RX ring for the MT76x0U: src/mt76usb's shared ring with this backend's
 * parser (rx.cpp) plugged in. Receive-only, so the ring is started without
 * its TX half; MCU commands go out synchronously on EP 0x08 (mcu.cpp).
 */
#include <string.h>
#include "internal.h"

static_assert(sizeof(struct mt76x0u_rx_info) <= MT76USB_RX_INFO_MAX,
              "mt76x0u_rx_info must fit the ring's per-frame info buffer");

static int rx_parse(struct mt76usb_dev *d, uint8_t *buf, int n,
                    const uint8_t **frame, void *info)
{
	return mt0_rx_parse(static_cast<struct mt76x0u_dev *>(d), buf, n, frame,
	                    static_cast<struct mt76x0u_rx_info *>(info));
}

static void rx_deliver(mt76usb_fn cb, void *user, const uint8_t *frame,
                       size_t len, const void *info)
{
	/* Cast back to the type it was stored from in mt0_async_start(). */
	reinterpret_cast<mt76x0u_rx_cb>(cb)(
		user, frame, len, static_cast<const struct mt76x0u_rx_info *>(info));
}

const struct mt76usb_rx_ops mt0_rx_ops = { rx_parse, rx_deliver };

int mt0_async_start(struct mt76x0u_dev *d, mt76x0u_rx_cb cb, void *user)
{
	if (!cb) {
		ERR("RX ring start refused: no callback");
		return -1;
	}
	return mt76usb_ring_start(d, &mt0_rx_ops, reinterpret_cast<mt76usb_fn>(cb),
	                          user, 0);
}

int mt0_async_stop(struct mt76x0u_dev *d)
{
	return mt76usb_ring_stop(d);
}

int mt76x0u_rx_start(struct mt76x0u_dev *d, mt76x0u_rx_cb cb, void *user)
{
	if (!d) return -1;
	return mt0_async_start(d, cb, user);
}

int mt76x0u_rx_stop(struct mt76x0u_dev *d)
{
	if (!d) return -1;
	return mt0_async_stop(d);
}

void mt76x0u_get_stats(struct mt76x0u_dev *d, struct mt76x0u_stats *out)
{
	struct mt76usb_ring_stats st;

	if (!out) return;
	memset(out, 0, sizeof *out);
	if (!d) return;
	out->io_errors = mt76usb_io_errors(d);
	mt76usb_ring_stats(d, &st);
	if (!st.present) return;
	out->rx_frames = st.rx_frames;
	out->rx_dropped = st.rx_dropped;
	out->rx_invalid = st.rx_invalid;
	out->rx_err = st.rx_err;
	out->rx_no_device = st.no_device;
	out->rx_ring_dead = st.rx_active && st.rx_inflight == 0;
}
