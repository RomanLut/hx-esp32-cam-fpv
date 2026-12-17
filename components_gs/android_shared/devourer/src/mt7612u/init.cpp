/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Power-on, MAC reset and MAC start/stop. Ported verbatim from
 * mt76/mt76x2/usb_init.c, usb_mac.c and init.c - deliberately NOT minimised.
 * See docs/mt7612u.md: trimming this sequence is a post-bring-up activity, because a
 * 95%-correct init answers every register read and still radiates nothing.
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "internal.h"
#include "initvals.h"

/* ---- power ---- */

static void set_wlan_state(struct mt7612u_dev *d, int enable)
{
	uint32_t val = mt_rr(d, MT_WLAN_FUN_CTRL);

	if (enable)
		val |= MT_WLAN_FUN_CTRL_WLAN_EN | MT_WLAN_FUN_CTRL_WLAN_CLK_EN;
	else
		val &= ~(MT_WLAN_FUN_CTRL_WLAN_EN | MT_WLAN_FUN_CTRL_WLAN_CLK_EN);

	mt_wr(d, MT_WLAN_FUN_CTRL, val);
	mt_usleep(20);
}

static void reset_wlan(struct mt7612u_dev *d, int enable)
{
	uint32_t val;

	if (!enable) { set_wlan_state(d, enable); return; }

	val = mt_rr(d, MT_WLAN_FUN_CTRL);
	val &= ~MT_WLAN_FUN_CTRL_FRC_WL_ANT_SEL;

	if (val & MT_WLAN_FUN_CTRL_WLAN_EN) {
		val |= MT_WLAN_FUN_CTRL_WLAN_RESET_RF;
		mt_wr(d, MT_WLAN_FUN_CTRL, val);
		mt_usleep(20);
		val &= ~MT_WLAN_FUN_CTRL_WLAN_RESET_RF;
	}
	mt_wr(d, MT_WLAN_FUN_CTRL, val);
	mt_usleep(20);

	set_wlan_state(d, enable);
}

static void power_on_rf_patch(struct mt7612u_dev *d)
{
	mt_set(d, CFG_ADDR(0x130), BIT(0) | BIT(16));
	mt_usleep(1);
	mt_clear(d, CFG_ADDR(0x1c), 0xff);
	mt_set(d, CFG_ADDR(0x1c), 0x30);
	mt_wr(d, CFG_ADDR(0x14), 0x484f);
	mt_usleep(1);
	mt_set(d, CFG_ADDR(0x130), BIT(17));
	mt_usleep(200);
	mt_clear(d, CFG_ADDR(0x130), BIT(16));
	mt_usleep(100);
	mt_set(d, CFG_ADDR(0x14c), BIT(19) | BIT(20));
}

static void power_on_rf(struct mt7612u_dev *d, int unit)
{
	int shift = unit ? 8 : 0;
	uint32_t val = (BIT(1) | BIT(3) | BIT(4) | BIT(5)) << shift;

	mt_set(d, CFG_ADDR(0x130), BIT(0) << shift);   /* RF BG */
	mt_usleep(20);
	mt_set(d, CFG_ADDR(0x130), val);               /* RFDIG LDO/AFE/ABB/ADDA */
	mt_usleep(20);
	mt_clear(d, CFG_ADDR(0x130), BIT(2) << shift); /* RFDIG -> internal LDO */
	mt_usleep(20);

	power_on_rf_patch(d);
	mt_set(d, 0x530, 0xf);
}

static void power_on(struct mt7612u_dev *d)
{
	uint32_t val;

	mt_set(d, CFG_ADDR(MT_CFG_MTC_CTRL), MT_WLAN_MTC_CTRL_MTCMOS_PWR_UP);

	val = MT_WLAN_MTC_CTRL_STATE_UP | MT_WLAN_MTC_CTRL_PWR_ACK |
	      MT_WLAN_MTC_CTRL_PWR_ACK_S;
	if (!mt_poll(d, CFG_ADDR(MT_CFG_MTC_CTRL), val, val, 1000))
		WARN("MTCMOS power-up did not ack");

	mt_clear(d, CFG_ADDR(MT_CFG_MTC_CTRL), 0x7fu << 16);
	mt_usleep(20);
	mt_clear(d, CFG_ADDR(MT_CFG_MTC_CTRL), 0xfu << 24);
	mt_usleep(20);
	mt_set(d, CFG_ADDR(MT_CFG_MTC_CTRL), 0xfu << 24);
	mt_clear(d, CFG_ADDR(MT_CFG_MTC_CTRL), 0xfff);

	mt_clear(d, CFG_ADDR(0x1204), BIT(3));  /* AD/DA power down off */
	mt_set(d, CFG_ADDR(0x80), BIT(0));      /* WLAN function enable */
	mt_clear(d, CFG_ADDR(0x64), BIT(18));   /* release BBP soft reset */

	power_on_rf(d, 0);
	power_on_rf(d, 1);
}

static void init_dma(struct mt7612u_dev *d)
{
	uint32_t val = mt_rr(d, CFG_ADDR(MT_USB_U3DMA_CFG));

	val |= MT_USB_DMA_CFG_RX_DROP_OR_PAD | MT_USB_DMA_CFG_RX_BULK_EN |
	       MT_USB_DMA_CFG_TX_BULK_EN;
	/* Aggregation off: one URB carries exactly one RX frame, which is what
	 * makes the RX path in rx.c a straight parse with no de-aggregation. */
	val &= ~MT_USB_DMA_CFG_RX_BULK_AGG_EN;
	mt_wr(d, CFG_ADDR(MT_USB_U3DMA_CFG), val);
}

/* ---- MAC ---- */

static void mac_fixup_xtal(struct mt7612u_dev *d)
{
	int8_t offset = 0;
	uint16_t eep = mt_ee(d, MT_EE_XTAL_TRIM_2);

	offset = eep & 0x7f;
	if ((eep & 0xff) == 0xff)
		offset = 0;
	else if (eep & 0x80)
		offset = (int8_t)-offset;

	eep >>= 8;
	if (eep == 0x00 || eep == 0xff) {
		eep = mt_ee(d, MT_EE_XTAL_TRIM_1) & 0xff;
		if (eep == 0x00 || eep == 0xff)
			eep = 0x14;
	}
	eep &= 0x7f;

	mt_rmw(d, CFG_ADDR(MT_XO_CTRL5), MT_XO_CTRL5_C2_VAL,
	       FIELD_PREP(MT_XO_CTRL5_C2_VAL, (uint32_t)(eep + offset)));
	mt_set(d, CFG_ADDR(MT_XO_CTRL6), MT_XO_CTRL6_C2_CTRL);

	mt_wr(d, 0x504, 0x06000000);
	mt_wr(d, 0x50c, 0x08800000);
	mt_usleep(5000);
	mt_wr(d, 0x504, 0x0);

	/* SIFS 16us -> 13us */
	mt_rmw(d, MT_XIFS_TIME_CFG, MT_XIFS_TIME_CFG_OFDM_SIFS,
	       FIELD_PREP(MT_XIFS_TIME_CFG_OFDM_SIFS, 0xd));
	mt_rmw(d, MT_BKOFF_SLOT_CFG, MT_BKOFF_SLOT_CFG_CC_DELAY,
	       FIELD_PREP(MT_BKOFF_SLOT_CFG_CC_DELAY, 1));

	mt_clear(d, MT_FCE_L2_STUFF, MT_FCE_L2_STUFF_WR_MPDU_LEN_EN);

	switch (FIELD_GET(MT_EE_NIC_CONF_2_XTAL_OPTION, mt_ee(d, MT_EE_NIC_CONF_2))) {
	case 0: mt_wr(d, MT_XO_CTRL7, 0x5c1fee80); break;
	case 1: mt_wr(d, MT_XO_CTRL7, 0x5c1feed0); break;
	default: break;
	}
}

static void mac_reset(struct mt7612u_dev *d)
{
	mt_wr(d, MT_WPDMA_GLO_CFG, BIT(4) | BIT(5));
	mt_wr(d, MT_PBF_TX_MAX_PCNT, 0xefef3f1f);
	mt_wr(d, MT_PBF_RX_MAX_PCNT, 0xfebf);

	for (unsigned i = 0; i < sizeof mt7612u_mac_initvals / sizeof mt7612u_mac_initvals[0]; i++)
		mt_wr(d, mt7612u_mac_initvals[i].reg, mt7612u_mac_initvals[i].val);

	mt_wr(d, MT_TX_LINK_CFG, 0x1020);
	mt_wr(d, MT_AUTO_RSP_CFG, 0x13);
	/* Low 12 bits are the maximum on-air length INCLUDING the 4-byte FCS,
	 * so this 0xf00 is 3840 on air and 3836 of MPDU. Cached rather than
	 * re-read by mt7612u_get_caps(), which is a const snapshot and must not
	 * touch the bus. Measured to the byte: 3836 arrives, 3837 does not. */
	mt_wr(d, MT_MAX_LEN_CFG, 0x2f00);
	d->max_mpdu_rx = (uint16_t)((0x2f00 & 0xfff) - 4);

	mt_wr(d, MT_WMM_AIFSN, 0x2273);
	mt_wr(d, MT_WMM_CWMIN, 0x2344);
	mt_wr(d, MT_WMM_CWMAX, 0x34aa);

	mt_clear(d, MT_MAC_SYS_CTRL,
	         MT_MAC_SYS_CTRL_RESET_CSR | MT_MAC_SYS_CTRL_RESET_BBP);

	/* is_mt7612(): coexistence off. */
	mt_clear(d, MT_COEXCFG0, MT_COEXCFG0_COEX_EN);

	mt_set(d, MT_EXT_CCA_CFG, 0xf000);
	mt_clear(d, MT_TX_ALC_CFG_4, BIT(31));

	mac_fixup_xtal(d);
}

static void mac_setaddr(struct mt7612u_dev *d)
{
	const uint8_t *a = d->macaddr;
	uint8_t zero[8] = { 0 };
	uint32_t dw0 = (uint32_t)a[0] | ((uint32_t)a[1] << 8) |
	               ((uint32_t)a[2] << 16) | ((uint32_t)a[3] << 24);
	uint32_t dw1 = (uint32_t)a[4] | ((uint32_t)a[5] << 8);

	mt_wr(d, MT_MAC_ADDR_DW0, dw0);
	/* NOTE: the U2ME byte (bits 23:16) is write-only on this silicon - it
	 * always reads back 0. Do not use it as a write-probe. */
	mt_wr(d, MT_MAC_ADDR_DW1, dw1 | FIELD_PREP(MT_MAC_ADDR_DW1_U2ME_MASK, 0xff));

	mt_wr(d, MT_MAC_BSSID_DW0, dw0);
	mt_wr(d, MT_MAC_BSSID_DW1, dw1 |
	      FIELD_PREP(MT_MAC_BSSID_DW1_MBSS_MODE, 3) |
	      MT_MAC_BSSID_DW1_MBSS_LOCAL_BIT);
	mt_rmw(d, MT_MAC_BSSID_DW1, MT_MAC_BSSID_DW1_MBEACON_N,
	       FIELD_PREP(MT_MAC_BSSID_DW1_MBEACON_N, 7));

	/* mt76x02_mac_set_bssid() masks the index to 3 bits, so this covers
	 * APC BSSID slots 0..7 at 0x1090..0x10cc. Do NOT guess this base:
	 * 0x1200 is MT_MAC_STATUS, and zeroing 128 bytes from there walks over
	 * live MAC registers. */
	for (int i = 0; i < 16; i++) {
		int idx = i & 7;

		mt_wr(d, MT_MAC_APC_BSSID_L(idx), 0);
		mt_rmw(d, MT_MAC_APC_BSSID_H(idx), MT_MAC_APC_BSSID_H_ADDR, 0);
	}
	(void)zero;
}

static void wcid_and_key_clear(struct mt7612u_dev *d)
{
	uint8_t zero32[32] = { 0 };

	for (int i = 0; i < 256; i++) {
		mt_wr(d, MT_WCID_ATTR(i), 0);
		if (i < 128)
			mt_wr_copy(d, MT_WCID_ADDR(i), zero32, 8);
	}
	for (int bss = 0; bss < 16; bss++) {
		for (int k = 0; k < 4; k++) {
			uint32_t v = mt_rr(d, MT_SKEY_MODE(bss));

			v &= ~(MT_SKEY_MODE_MASK << MT_SKEY_MODE_SHIFT(bss, k));
			mt_wr(d, MT_SKEY_MODE(bss), v);
			mt_wr_copy(d, MT_SKEY(bss, k), zero32, 32);
		}
	}
}

/* The value every station cell measured; the named bits must spell it. */
static_assert(MT_RX_FILTR_CFG_MANAGED == 0x00015f97u,
              "MT_RX_FILTR_CFG_MANAGED must stay the measured 0x00015f97");

int mt_mac_start(struct mt7612u_dev *d, int enable_rx)
{
	/* Refuse rather than wedge.  The receiver running with nothing draining
	 * EP 4 puts this part below the USB level; on a quiet channel the gap
	 * is survivable, which is why it went unnoticed, but at 80% channel
	 * busy the FIFO overflows inside it and the RX DMA stops for good.
	 * Measured: the inverted order delivers 3 frames where the correct one
	 * delivers 5500/s.  mt7612u_start() has always derived this from
	 * rx_active - this makes the internal entry point equally safe. */
	if (enable_rx == MT_RX_DRAIN_RING && !mt76usb_ring_rx_active(d)) {
		ERR("mac_start(MT_RX_DRAIN_RING) with no ring draining EP4 - call "
		    "mt7612u_rx_start() first, or pass MT_RX_DRAIN_SYNC");
		return -1;
	}
	/* SYNC claims EP 4 before any register is touched: a ring already
	 * reading it would share it with this thread's mt_rx_one(), and a
	 * refusal must leave that ring's receiver and filter as they are. SYNC
	 * is already ours on a repeated start. Under io_lock, as the ring's
	 * claim is: mcu_wait_resp() holds it from its owner check through its
	 * drain, so the claim cannot land in between. */
	bool claimed_now = false;
	if (enable_rx == MT_RX_DRAIN_SYNC) {
		std::lock_guard<std::recursive_mutex> lk(d->io_lock);
		int owner = MT_EP4_NONE;
		claimed_now = d->ep4_owner.compare_exchange_strong(owner, MT_EP4_SYNC);
		if (!claimed_now && owner != MT_EP4_SYNC) {
			ERR("mac_start(MT_RX_DRAIN_SYNC) while an RX ring owns EP 4");
			return -1;
		}
	}
	mt_wr(d, MT_MAC_SYS_CTRL, MT_MAC_SYS_CTRL_ENABLE_TX);
	if (!mt_poll(d, MT_WPDMA_GLO_CFG,
	             MT_WPDMA_GLO_CFG_TX_DMA_BUSY | MT_WPDMA_GLO_CFG_RX_DMA_BUSY,
	             0, 200000)) {
		ERR("mac_start: WPDMA stayed busy");
		if (claimed_now) {	/* the receiver never came on: nothing to own */
			int sync = MT_EP4_SYNC;
			d->ep4_owner.compare_exchange_strong(sync, MT_EP4_NONE);
		}
		return -1;
	}
	mt_wr(d, MT_RX_FILTR_CFG, MT_RX_FILTR_CFG_MANAGED);
	/* Only turn the receiver on when the caller will actually drain EP 4.
	 * mt76's mac_start always sets both bits, but mt76 also keeps RX URBs
	 * permanently queued; a TX-only injector that never reads has no such
	 * backstop. */
	mt_wr(d, MT_MAC_SYS_CTRL, MT_MAC_SYS_CTRL_ENABLE_TX |
	      (enable_rx ? MT_MAC_SYS_CTRL_ENABLE_RX : 0));
	return 0;
}

/*
 * Silence the receiver, leaving TX as it was. This is the first half of a
 * teardown: mt_mac_stop() below does not clear ENABLE_RX until after its own
 * mt_rx_flush() and a TX-idle wait of up to 150 ms, and mt_async_stop() reaps
 * the EP 4 ring before even that - so without this the MAC keeps filling a
 * receive pipe nobody is draining, which on a busy channel is the FIFO
 * overflow that stops RX DMA for good. It is the exact window mt_mac_start()
 * refuses to create, reached at the end of every session.
 *
 * mt_clear() leaves RX enabled if its read half fails; acceptable here because
 * mt_mac_stop() clears the register outright a moment later.
 */
void mt_mac_rx_disable(struct mt7612u_dev *d)
{
	if (!d || !d->h) return;
	mt_clear(d, MT_MAC_SYS_CTRL, MT_MAC_SYS_CTRL_ENABLE_RX);
	int sync = MT_EP4_SYNC;	/* a ring stays the owner until mt_async_stop() */
	d->ep4_owner.compare_exchange_strong(sync, MT_EP4_NONE);
}

int mt_mac_stop(struct mt7612u_dev *d)
{
	uint32_t rts_cfg = mt_rr(d, MT_TX_RTS_CFG);

	mt_rx_flush(d);

	mt_wr(d, MT_TX_RTS_CFG, rts_cfg & ~MT_TX_RTS_CFG_RETRY_LIMIT);
	mt_clear(d, MT_TXOP_CTRL_CFG, MT_TXOP_ED_CCA_EN);
	mt_clear(d, MT_TXOP_HLDR_ET, MT_TXOP_HLDR_TX40M_BLK_EN);

	for (int i = 0; i < 2000; i++) {
		if (!(mt_rr(d, CFG_ADDR(MT_USB_U3DMA_CFG)) & MT_USB_DMA_CFG_TX_BUSY) && i > 10)
			break;
		mt_usleep(75);
	}
	mt_clear(d, MT_MAC_SYS_CTRL,
	         MT_MAC_SYS_CTRL_ENABLE_RX | MT_MAC_SYS_CTRL_ENABLE_TX);

	for (int i = 0; i < 1000; i++) {
		if (!(mt_rr(d, MT_MAC_STATUS) & MT_MAC_STATUS_TX) &&
		    !mt_rr(d, MT_BBP(IBI, 12)))
			break;
		mt_usleep(15);
	}
	if (!mt_poll(d, MT_MAC_STATUS, MT_MAC_STATUS_RX, 0, 200000))
		WARN("MAC RX failed to stop");
	int sync = MT_EP4_SYNC;	/* a ring stays the owner until mt_async_stop() */
	d->ep4_owner.compare_exchange_strong(sync, MT_EP4_NONE);

	mt_wr(d, MT_TX_RTS_CFG, rts_cfg);
	return 0;
}

void mt_phy_set_rxpath(struct mt7612u_dev *d)
{
	uint32_t val = mt_rr(d, MT_BBP(AGC, 0));

	val &= ~BIT(4);
	if ((d->chainmask & 0xf) == 2)
		val |= BIT(3);
	else
		val &= ~BIT(3);
	mt_wr(d, MT_BBP(AGC, 0), val);
	(void)mt_rr(d, MT_BBP(AGC, 0));
}

void mt_phy_set_txdac(struct mt7612u_dev *d)
{
	if (((d->chainmask >> 8) & 0xf) == 2)
		mt_set(d, MT_BBP(TXBE, 5), 0x3);
	else
		mt_clear(d, MT_BBP(TXBE, 5), 0x3);
}

/* Exposed so the bringup gate can check whether our reset actually clears the
 * firmware-running state - the closest thing to a cold boot available here,
 * since no hub on this host supports per-port power switching. */
void mt_power_cycle(struct mt7612u_dev *d)
{
	reset_wlan(d, 1);
	power_on(d);
}

int mt_init_hardware(struct mt7612u_dev *d, const char *fw_dir)
{
	/* Bracket the whole bring-up: several hundred writes here are a
	 * verbatim port of mt76's init sequence and are best-effort at the call
	 * site, so the sequence checks the accumulator at its boundary instead.
	 * Without this a write that exhausted its retries left the MAC or the
	 * BBP partly programmed and this function still returned success. */
	mt_io_clear(d);

	mt_power_cycle(d);

	if (!mt_wait_for_mac(d)) { ERR("MAC not ready after power on"); return -1; }

	if (mt_fw_init(d, fw_dir))
		return -1;

	if (!mt_poll(d, MT_WPDMA_GLO_CFG,
	             MT_WPDMA_GLO_CFG_TX_DMA_BUSY | MT_WPDMA_GLO_CFG_RX_DMA_BUSY,
	             0, 100000)) {
		ERR("WPDMA busy after firmware load");
		return -1;
	}
	if (!mt_wait_for_mac(d)) { ERR("MAC not ready after firmware"); return -1; }

	init_dma(d);

	if (mt_mcu_function_select(d, Q_SELECT, 1)) return -1;
	if (mt_mcu_set_radio_state(d, 1)) return -1;

	mac_reset(d);
	mac_setaddr(d);

	if (!mt_poll(d, MT_MAC_STATUS, MT_MAC_STATUS_TX | MT_MAC_STATUS_RX, 0, 100000))
		WARN("TX/RX not idle before table clear");

	wcid_and_key_clear(d);

	/* Free-run the TSF counter. mt76 turns this on as part of beacon
	 * configuration, which an injector otherwise skips entirely - but
	 * without it MT_TSF_TIMER_DW0/DW1 read zero forever and ReadTsf is
	 * useless. TIMER_EN only; no TBTT, no beacon transmission. */
	mt_set(d, MT_BEACON_TIME_CFG, MT_BEACON_TIME_CFG_TIMER_EN);

	mt_rmw(d, MT_US_CYC_CFG, MT_US_CYC_CNT, FIELD_PREP(MT_US_CYC_CNT, 0x1e));
	mt_wr(d, MT_TXOP_CTRL_CFG, 0x583f);

	if (mt_mcu_load_cr(d, MT_RF_BBP_CR, 0, 0)) return -1;

	mt_phy_set_rxpath(d);
	mt_phy_set_txdac(d);

	/* Leave no half-full RX ring behind for the next run to inherit. */
	mt_rx_flush(d);

	if (mt_mac_stop(d))
		return -1;
	if (mt_io_errors(d)) {
		ERR("bring-up completed with %u failed register transfers - the "
		    "MAC or BBP is only partly programmed, refusing to report "
		    "success", mt_io_errors(d));
		return -1;
	}
	return 0;
}

/* --- the public lifecycle, as declared in include/mt7612u/mt7612u.h --- */

/* EEPROM + full bring-up, once the transport is up either way. */
static struct mt7612u_dev *bring_up(struct mt7612u_dev *d, const char *fw_dir,
                                    const char **err)
{
	if (mt_eeprom_init(d)) {
		if (err) *err = "EEPROM image did not validate";
		goto fail;
	}
	if (mt_init_hardware(d, fw_dir)) {
		if (err) *err = "hardware init failed (see log)";
		goto fail;
	}
	return d;

fail:
	mt_close(d);
	delete d;
	return NULL;
}

struct mt7612u_dev *mt7612u_open(const char *fw_dir, const char **err)
{
	return mt7612u_open_selected(NULL, fw_dir, err);
}

struct mt7612u_dev *mt7612u_open_selected(const char *selector,
                                          const char *fw_dir, const char **err)
{
	struct mt7612u_dev *d = NULL;

	/* See mt_async_start(): nothrow does not cover a member constructor that
	 * allocates, and nothing may throw across the extern "C" boundary. */
	try {
		d = new mt7612u_dev{};
	} catch (...) {
		d = NULL;
	}

	if (!d) {
		if (err) *err = "out of memory";
		return NULL;
	}
	d->dev_selector = selector;
	if (mt_open(d, err)) { mt76usb_state_destroy(d); delete d; return NULL; }
	return bring_up(d, fw_dir, err);
}

struct mt7612u_dev *mt7612u_open_handle(void *h, void *ctx, const char *fw_dir,
                                        const char **err)
{
	struct mt7612u_dev *d = NULL;

	/* See mt_async_start(): nothrow does not cover a member constructor that
	 * allocates, and nothing may throw across the extern "C" boundary. */
	try {
		d = new mt7612u_dev{};
	} catch (...) {
		d = NULL;
	}

	if (!d) {
		if (err) *err = "out of memory";
		return NULL;
	}
	if (mt_adopt(d, (libusb_device_handle *)h, (libusb_context *)ctx, err)) {
		mt76usb_state_destroy(d);
		delete d;
		return NULL;
	}
	return bring_up(d, fw_dir, err);
}

void mt7612u_close(struct mt7612u_dev *d)
{
	if (!d) return;
	/* RX off BEFORE the ring is cancelled - mt_async_stop() reaps the EP 4
	 * drainer, and mt_mac_stop() would not clear ENABLE_RX until after its
	 * flush and TX-idle wait. See mt_mac_rx_disable(). */
	/* From the RX callback the ring cannot be stopped (the stop would wait
	 * on the completion that is calling it), so the device is not freed. */
	if (mt76usb_ring_on_event_thread(d)) {
		ERR("close refused: called from the RX callback");
		return;
	}
	if (d->h) mt_mac_rx_disable(d);
	mt_async_stop(d);
	if (d->h) mt_mac_stop(d);
	mt_close(d);
	delete d;
}

/*
 * Enable the MAC. TX always; RX only when an RX ring is already draining
 * EP 4 - the receiver running with nothing reading is what wedges this part
 * below the USB level, recoverable only by a physical replug. Call
 * mt7612u_rx_start() first if you want to receive.
 */
int mt7612u_start(struct mt7612u_dev *d)
{
	if (!d) return -1;
	return mt_mac_start(d, mt76usb_ring_rx_active(d));
}

int mt7612u_stop(struct mt7612u_dev *d)
{
	if (!d) return -1;
	return mt_mac_stop(d);
}

/*
 * Monitor receive filter.
 *
 * mt_mac_start() leaves MT_RX_FILTR_CFG at MT_RX_FILTR_CFG_MANAGED
 * (0x00015f97), which is what mt76 programs for a managed station: control
 * frames and unicast not addressed here are dropped (regs.h has the bits). A
 * monitor consumer wants the opposite, so this clears everything except the
 * two error classes.
 *
 * DUP deliberately stays clear: duplicate suppression would hide the
 * retransmissions an ACK-responder test counts.
 *
 * While a station identity is armed the station owns the filter: this then
 * keeps the managed filter in place and only records the request, which the
 * station's clear (or a drop) installs (mt7612u_sta_rx_filter_request).
 */
int mt7612u_set_monitor_rx(struct mt7612u_dev *d, int keep_corrupted)
{
	uint32_t filtr = MT_RX_FILTR_CFG_PHY_ERR;

	if (!d) return -1;
	if (!keep_corrupted)
		filtr |= MT_RX_FILTR_CFG_CRC_ERR;
	mt_wr(d, MT_RX_FILTR_CFG,
	      mt7612u_sta_rx_filter_request(&d->sta, filtr,
	                                    MT_RX_FILTR_CFG_MANAGED));
	return 0;
}

/* --- MIB link statistics --------------------------------------------------
 *
 * Every counter here is read-and-clear in hardware: mt76x02_mac_reset_counters()
 * zeroes them by reading, and mt76x02_mac_cc_reset() documents the channel
 * timers the same way. So there is nothing to difference - each read *is* the
 * interval - and two pollers would steal each other's counts.
 */
static uint64_t stats_now_us(void)
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
	           std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* Was file-static, so two adapters opened in one process overwrote each
 * other's mark and both reported a nonsense interval_us - and every MIB
 * counter here is read-and-clear, so the rates derived from it were wrong for
 * both. Per device now. */

int mt7612u_link_stats_start(struct mt7612u_dev *d)
{
	struct mt7612u_link_stats discard;

	if (!d) return -1;
	/* Exactly mt76x02_mac_cc_reset()'s configuration: TX, RX, NAV and EIFS
	 * all count as busy, which is what makes ch_busy an airtime figure
	 * rather than a receive-only one. */
	mt_wr(d, MT_CH_TIME_CFG,
	      MT_CH_TIME_CFG_TIMER_EN | MT_CH_TIME_CFG_TX_AS_BUSY |
	      MT_CH_TIME_CFG_RX_AS_BUSY | MT_CH_TIME_CFG_NAV_AS_BUSY |
	      MT_CH_TIME_CFG_EIFS_AS_BUSY | MT_CH_CCA_RC_EN |
	      FIELD_PREP(MT_CH_TIME_CFG_CH_TIMER_CLR, 1));
	/* One read to clear everything, so the first real sample is clean. Its
	 * own disturbance flag is cleared below: arming is not a theft. */
	mt7612u_link_stats(d, &discard);
	d->ch_time_disturbed = 0;
	/* Arming is what makes a ch_time reading meaningful, so the interval
	 * STARTS here — not at whatever the previous session left behind, and not
	 * at "unknown". Stamping now rather than zeroing is what lets the first
	 * read after an arm report its own denominator: with a zero mark it came
	 * back window_us=0, and a busy percentage whose window is unknown is not
	 * a measurement a ranker can compare across channels. */
	d->ch_time_armed = 1;
	d->ch_time_last_us = stats_now_us();
	return 0;
}

/* Re-arm the CHANNEL TIMERS only, and restart their interval mark.
 *
 * Deliberately not mt7612u_link_stats_start(): that one also read-and-clears
 * the whole MIB block and resets the link-stats interval, which belongs to the
 * 1 Hz telemetry caller. Arming a busy window per survey dwell through that
 * path would reset the tick's interval several times a second and corrupt
 * every rate it reports. The channel timers have their own clear bit and their
 * own mark, so the two callers need not collide. */
int mt7612u_ch_time_arm(struct mt7612u_dev *d)
{
	uint32_t discard;

	if (!d) return -1;
	/* Same configuration mt76's mt76x02_mac_cc_reset() uses, with the
	 * timer-clear field set so the counters restart from zero here. */
	mt_wr(d, MT_CH_TIME_CFG,
	      MT_CH_TIME_CFG_TIMER_EN | MT_CH_TIME_CFG_TX_AS_BUSY |
	      MT_CH_TIME_CFG_RX_AS_BUSY | MT_CH_TIME_CFG_NAV_AS_BUSY |
	      MT_CH_TIME_CFG_EIFS_AS_BUSY | MT_CH_CCA_RC_EN |
	      FIELD_PREP(MT_CH_TIME_CFG_CH_TIMER_CLR, 1));
	/* The pair is read-and-clear, so one throwaway read is the barrier
	 * between whatever accumulated before and the window opening now. */
	if (mt_rr_chk(d, MT_CH_BUSY, &discard) || mt_rr_chk(d, MT_CH_IDLE, &discard))
		return -1;
	d->ch_time_armed = 1;
	d->ch_time_disturbed = 0;
	d->ch_time_last_us = stats_now_us();
	return 0;
}

/* Did anything read-and-clear the channel timers behind an armed window? See
 * the header. Reports and clears. */
int mt7612u_ch_time_disturbed(struct mt7612u_dev *d)
{
	int was;

	if (!d) return 0;
	was = d->ch_time_disturbed;
	d->ch_time_disturbed = 0;
	return was;
}

/* Channel timers only. See the header for why this is not link_stats(). */
int mt7612u_ch_time(struct mt7612u_dev *d, uint32_t *busy, uint32_t *idle,
                    uint32_t *interval_us)
{
	uint64_t now = stats_now_us();
	uint32_t b = 0, i = 0;

	if (!d || !busy || !idle) return -1;
	/* Refuse while unarmed. The timers only count once MT_CH_TIME_CFG has been
	 * written, and the registers hold whatever a previous session left — which
	 * a busy+idle ratio would otherwise turn into a perfectly plausible
	 * percentage for a window that was never measured. */
	if (!d->ch_time_armed) return -1;
	/* Checked reads: mt_rr() returns ~0u on a failed control transfer, and
	 * an unchecked read here would surface as a 100%-busy channel rather
	 * than as the absent reading it is. */
	if (mt_rr_chk(d, MT_CH_BUSY, &b) || mt_rr_chk(d, MT_CH_IDLE, &i))
		return -1;

	*busy = b;
	*idle = i;
	if (interval_us)
		*interval_us = d->ch_time_last_us
		                   ? (uint32_t)(now - d->ch_time_last_us)
		                   : 0; /* first call: no previous mark */
	d->ch_time_last_us = now;
	return 0;
}

int mt7612u_link_stats(struct mt7612u_dev *d, struct mt7612u_link_stats *out)
{
	uint64_t now = stats_now_us();
	uint32_t v;

	if (!d || !out) return -1;
	memset(out, 0, sizeof *out);
	out->interval_us = d->stats_last_us ? (uint32_t)(now - d->stats_last_us) : 0;
	d->stats_last_us = now;

	out->ch_busy = mt_rr(d, MT_CH_BUSY);
	out->ch_idle = mt_rr(d, MT_CH_IDLE);
	/* Those two are read-and-clear and are the SAME registers a ch_time
	 * window accumulates in, so this poll just took its counts. Flag it
	 * rather than let the window report the remainder as a full reading. */
	if (d->ch_time_armed)
		d->ch_time_disturbed = 1;

	v = mt_rr(d, MT_RX_STAT_0);
	out->rx_crc_err = (uint16_t)FIELD_GET(MT_RX_STAT_0_CRC_ERRORS, v);
	out->rx_phy_err = (uint16_t)FIELD_GET(MT_RX_STAT_0_PHY_ERRORS, v);
	v = mt_rr(d, MT_RX_STAT_1);
	out->rx_false_cca = (uint16_t)FIELD_GET(MT_RX_STAT_1_CCA_ERRORS, v);
	out->rx_plcp_err = (uint16_t)FIELD_GET(MT_RX_STAT_1_PLCP_ERRORS, v);
	v = mt_rr(d, MT_RX_STAT_2);
	out->rx_dup_err = (uint16_t)FIELD_GET(MT_RX_STAT_2_DUP_ERRORS, v);
	out->rx_overflow = (uint16_t)FIELD_GET(MT_RX_STAT_2_OVERFLOW_ERRORS, v);

	for (int i = 0; i < 16; i++) {
		v = mt_rr(d, MT_TX_AGG_CNT(i));
		out->agg_cnt[i * 2]     = (uint16_t)(v & 0xffff);
		out->agg_cnt[i * 2 + 1] = (uint16_t)(v >> 16);
	}

	/* The temperature sensor needs the MCU to sample it first. Its raw
	 * value is relative to a per-part 25 C reference in the EEPROM, which
	 * this port does not read, so the raw code is reported as-is rather
	 * than converted to a wrong number of degrees. */
	out->temp_c = INT8_MIN;
	if (!mt_mcu_calibrate(d, MCU_CAL_TEMP_SENSOR, 0)) {
		uint32_t t;

		if (!mt_rr_chk(d, MT_TEMP_SENSOR, &t))
			out->temp_c = (int8_t)FIELD_GET(MT_TEMP_SENSOR_VAL, t);
	}
	return 0;
}
