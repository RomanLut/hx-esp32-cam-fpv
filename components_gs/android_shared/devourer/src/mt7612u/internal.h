/* SPDX-License-Identifier: BSD-3-Clause-Clear */
#ifndef MT7612U_INTERNAL_H
#define MT7612U_INTERNAL_H

/* The USB transport is src/mt76usb, shared with src/mt76x0u: this subtree
 * derives its device from mt76usb_dev and calls the transport through the
 * mt_ wrappers below. C++ only (std:: sync types: MSVC has no <pthread.h>);
 * nothing outside the subtree includes this header, and the public C ABI in
 * include/mt7612u/mt7612u.h stays C-includable. */
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "../mt76usb/mt76usb.h"
#include "StationIdentity.h"
#include "regs.h"
#include "Mt7612uRxCorr.h"
#include "include/mt7612u/mt7612u.h"

/* Per-rate TX power, 0.5 dB units, exactly mt76x02_rate_power's layout. */
struct mt_rate_power {
	union {
		struct { int8_t cck[4], ofdm[8], ht[16], vht[2]; };
		int8_t all[30];
	};
};

struct mt_tx_power_info {
	uint8_t target_power;
	int8_t  delta_bw40, delta_bw80;
	struct { int8_t tssi_slope, tssi_offset, target_power, delta; } chain[2];
};

/* EEPROM-derived values the host computes with (firmware does the rest). */
struct mt7612u_cal {
	/* The per-channel RSSI correction (mt76x02_mac_get_rssi's two chain
	 * offsets and the LNA gain), packed into one word so that a retune
	 * publishes all three at once. mt_read_rx_gain() rewrites them on every
	 * tune from the caller's thread while mt_rx_parse() reads them on the
	 * libusb event thread for every frame; as three separate bytes a frame
	 * parsed mid-retune got the new offset with the old LNA gain - a wrong
	 * RSSI, which ThreadSanitizer reported against real hardware. One
	 * relaxed atomic word is the whole fix: the reader sees either the old
	 * triple or the new, never a mix, and the hot path pays one load.
	 * Encode/decode with mt_rx_corr_pack()/mt_rx_corr_unpack()
	 * (Mt7612uRxCorr.h). */
	std::atomic<uint32_t> rx_corr;
	int8_t  high_gain[2];
	uint8_t init_cal_done;
	uint8_t channel_cal_done;
	uint32_t mcu_gain;
	uint8_t  agc_gain_init[2];
	uint8_t  tssi_cal_done;
	/* mt76x2's periodic gain tracking.  low_gain starts at -1 so the first
	 * tick always programs a gain class rather than trusting the initvals. */
	uint8_t  agc_gain_cur[2];
	uint8_t  agc_gain_adjust;
	int8_t   low_gain;
	/* There is deliberately no averaged-RSSI field here.  mt76 feeds the gain
	 * class from mt76_get_min_avg_rssi() (util.c:72), which averages ASSOCIATED
	 * stations; a monitor consumer has none, so mt76 substitutes -75 and never
	 * leaves the middle class.  Driving it from every frame the receiver parses
	 * instead - neighbours included - let a -40 dBm neighbour AP step the gain
	 * down against a wanted peer at -80 dBm, which is less faithful than doing
	 * nothing.  phy_update_channel_gain() now uses mt76's -75 directly, and the
	 * RX hot path does no cross-thread write at all. */
};

#define MT_RX_RING  MT76USB_RX_RING
#define MT_TX_RING  MT76USB_TX_RING
#define MT_RX_BUFSZ MT76USB_RX_BUFSZ
#define MT_USB_AGG_BUF  16384   /* one aggregated bulk-OUT transfer */

/*
 * ONE ceiling for everything that reaches the async ring (one slot of the
 * shared ring's TX half, MT76USB_TX_BUFSZ).
 *
 * This was 2048 while mt_tx_raw() built up to MT_TX_BUF_MAX (4096) and
 * mt7612u_send_packets() up to MT_USB_AGG_BUF (16384), and both route through
 * the ring whenever an RX loop is running - which is the normal integrated
 * shape. So a frame over ~2 KB was refused after being built, and every
 * multi-frame batch reported zero accepted. The sync path has no ring, which
 * is exactly why the mtu sweep never saw it. Checked at compile time below.
 */
#define MT_TX_BUFSZ MT76USB_TX_BUFSZ

/*
 * One page, matching MT_RX_BUFSZ. The old 2048 silently capped a single frame
 * at 2016 B while mt7612u_send_packets() bounded only against the 16 KB
 * aggregate buffer, so the two public TX entry points disagreed about the
 * largest frame this backend accepts.
 *
 * 4096 is a deliberate choice, not the hardware's limit: measured on air, this
 * part transmits at least 7900 B and an RTL8812AU decoded 60/60 at every size
 * up to that with zero CRC errors - far past 802.11's 2304 non-A-MSDU MPDU
 * ceiling. It is capped here to match what this backend can RECEIVE, because
 * MT_RX_BUFSZ is one page and a frame larger than that is dropped without a
 * counter moving. Raising this means raising the RX buffer too.
 */
#define MT_TX_BUF_MAX 4096

/* Neither TX builder may outgrow the ring. A mismatch here is what made every
 * aggregate fail silently once an RX loop was up, so it is a build error now
 * rather than a runtime refusal. */
typedef char mt_tx_ceiling_covers_single_frame[MT_TX_BUF_MAX <= MT_TX_BUFSZ ? 1 : -1];
typedef char mt_tx_ceiling_covers_aggregate[MT_USB_AGG_BUF <= MT_TX_BUFSZ ? 1 : -1];
#define MT_USB_AGG_MAX  32      /* frames chained per transfer */

#define MT_EP4_NONE MT76USB_EP4_NONE   /* mt76usb_dev::ep4_owner values */
#define MT_EP4_RING MT76USB_EP4_RING
#define MT_EP4_SYNC MT76USB_EP4_SYNC

/* The transport state (handle, context, io_lock, io_err, the EP 4 owner, the
 * sync pool, the ring, tx_wire_failed) is the mt76usb_dev base; see
 * src/mt76usb/mt76usb.h for each field's reasoning. */
struct mt7612u_dev : mt76usb_dev {
	int      kernel_was_attached;
	int      keep_detached;
	/* 0 when the handle and context were handed in by a caller that keeps
	 * ownership of them - mt_close() must then release the interface but
	 * neither close the handle nor exit the context. */
	int      owns_handle;

	uint32_t rev;             /* MT_ASIC_VERSION, e.g. 0x76120044 */
	uint8_t  eeprom[MT7612U_EEPROM_SIZE];
	uint8_t  macaddr[6];
	uint16_t chainmask;       /* 0x202 = 2T2R */
	uint8_t  mcu_seq;
	/* Set when a mcu_wait_resp() gave up, so its reply may still land on
	 * EP 5 and desync the next command.  The stale-reply drain is paid only
	 * then: an unconditional drain costs a guaranteed 5 ms bulk timeout on
	 * every command, including the 3-6 inside each tune. */
	uint8_t  mcu_stale_pending;
	uint8_t  chan;
	uint8_t  bw;
	/* Observe-but-do-not-repair, for wedge experiments.  A field, not a
	 * getenv - the tool that wants the behaviour sets it before mt_open()
	 * (bringup does). True of the library as a whole now: the selector moved
	 * to a field too, so nothing here reads the environment. */
	uint8_t  no_autorecover;
	/* Which adapter to open, "<bus>-<port>" as bringup spells it, or NULL for
	 * "the first one". A field and not a getenv: this is a LIBRARY now
	 * (DEVOURER_MT7612U links it into libdevourer), and a library that picks
	 * its hardware from ambient process state can claim an adapter its caller
	 * never asked for. Points at caller-owned storage and is only read during
	 * mt_open(). */
	const char *dev_selector;
	/* The adapter's exclusivity lock (flock on the same file UsbDeviceLock
	 * uses), or -1. PER DEVICE, not a file-global: mt7612u_open_selected()
	 * makes one process holding two adapters a supported shape, and a single
	 * global fd meant opening B overwrote A's descriptor - so closing A
	 * released B's lock and leaked A's, leaving another process free to
	 * reset and claim B while A was still using it. */
	/* -1, NOT the 0 that value-initialising the device would give: 0 is
	 * stdin, and unlock_adapter() would close it on a device that never took
	 * a lock. */
	int lock_fd = -1;
	uint8_t  bw_clamp_warned;   /* the "never widen" notice is once, not per frame */
	int8_t   txpower_conf;      /* limit, 0.5 dB units (dBm * 2) */
	int8_t   target_power;
	int8_t   target_power_delta[2];
	int      enable_tpc;        /* per-packet TX_PWR_ADJ; mt76 defaults it off */
	struct mt_rate_power rate_power;
	struct mt7612u_cal cal;

	uint16_t max_mpdu_rx;     /* from MT_MAX_LEN_CFG at init, less the FCS */
	uint64_t stats_last_us;   /* previous mt7612u_link_stats() mark */
	int      ch_time_armed;   /* channel timers configured and zeroed */
	/* Set when mt7612u_link_stats() cleared the channel timers while a
	 * ch_time window was armed: the two share MT_CH_BUSY/MT_CH_IDLE, which
	 * are read-and-clear, so the telemetry poll takes the counts the window
	 * was accumulating. Without this the later read covers only the
	 * remainder while still claiming the full interval. */
	int      ch_time_disturbed;
	uint64_t ch_time_last_us; /* previous mt7612u_ch_time() mark — separate
	                           * from stats_last_us for the same reason it
	                           * is per-device: two readers sharing one mark
	                           * report nonsense intervals to both. */

	/* Oracle-diff log: every EP0 write we emit, in order. */
	uint8_t  ack_saved_mac[6];
	int      ack_saved;
	/* Set when mt7612u_beacon_start() was the one that retargeted the port
	 * identity, so mt7612u_beacon_stop() restores it - and does NOT when a
	 * caller had already armed an ACK responder, because then the identity is
	 * theirs and restoring would silently disarm it. */
	int      beacon_took_identity;

	/* Station identity (src/mt7612u/station.cpp). The BSSID is RECORDED,
	 * not programmed: in the arms measured the hardware BSSID registers made
	 * no difference to what a managed station receives, and MT_MAC_BSSID
	 * already has two owners. The host still needs the value - it is addr3
	 * on every frame a station transmits. docs/mt7612u-station-identity.md */
	struct mt7612u_sta_state sta;
	/* The addr2 AND addr3 mt7612u_beacon_start() programmed, so an in-place
	 * update can refuse a beacon that would change either. Both, because they
	 * land in different registers: addr2 in MT_MAC_ADDR and the MBSS base,
	 * addr3 in the APC BSSID slot. Guarding addr2 alone let an update move the
	 * BSSID the beacon advertises while the slot still held the old one - the
	 * AP beacons perfectly and acknowledges nobody, which is the exact failure
	 * this guard exists to prevent. The two are adjacent in the 802.11 header
	 * (bytes 10 and 16 of the 24-byte management header beacon_split()
	 * requires), so one memcpy covers them. */
	uint8_t  beacon_ident[12];
	FILE    *mculog = nullptr;
};

/* --- usb.cpp: open / close (the transport itself is src/mt76usb) --- */
int      mt_open(struct mt7612u_dev *d, const char **err);
/* Adopt a handle the caller already opened, reset and claimed. */
int      mt_adopt(struct mt7612u_dev *d, libusb_device_handle *h,
                  libusb_context *ctx, const char **err);
/*
 * Repair a device left wedged by a run that died mid transfer: silence the
 * receiver, drain EP 4, and pulse MT_USB_DMA_CFG_TX_CLR. Runs after identify
 * on BOTH open paths - a libusb-owning consumer arrives through mt_adopt(),
 * and skipping it there means the very failure this recovery exists to fix.
 * Honours d->no_autorecover (observe and report, repair nothing).
 */
void     mt_recover_usb(struct mt7612u_dev *d);
void     mt_close(struct mt7612u_dev *d);
/* Re-check a station arm against what MT_MAC_ADDR holds after a write to it:
 * drop it on a verified move, keep it (and say so) when the register cannot
 * be read, and with `allow_restore` re-arm one this operation dropped once
 * the identity is back. src/mt7612u/station.cpp. */
void     mt7612u_station_identity_check(struct mt7612u_dev *d, const char *who,
                                        int allow_restore);
/* mt7612u_set_ack_responder() naming its caller in that announcement - the
 * beacon path takes MT_MAC_ADDR through here too. src/mt7612u/caps.cpp. */
int      mt7612u_set_ack_responder_as(struct mt7612u_dev *d,
                                      const uint8_t mac[6], const char *who);
/* --- the shared transport (src/mt76usb), under this subtree's names ------ */
/* Checked read: 0 on success with *val filled, -1 on transport failure.
 * Prefer this anywhere the value drives a decision - 0xffffffff is a real
 * register value here and cannot serve as an error sentinel. */
inline int      mt_rr_chk(struct mt7612u_dev *d, uint32_t addr, uint32_t *val)
{ return mt76usb_rr_chk(d, addr, val); }
inline uint32_t mt_rr(struct mt7612u_dev *d, uint32_t addr) { return mt76usb_rr(d, addr); }
inline void     mt_wr(struct mt7612u_dev *d, uint32_t addr, uint32_t val) { mt76usb_wr(d, addr, val); }
/* Returns -1 without writing when the read half fails. */
inline int      mt_rmw(struct mt7612u_dev *d, uint32_t addr, uint32_t mask, uint32_t val)
{ return mt76usb_rmw(d, addr, mask, val); }
inline int      mt_wr_chk(struct mt7612u_dev *d, uint32_t addr, uint32_t val)
{ return mt76usb_wr_chk(d, addr, val); }
/* Register-I/O failure accumulator; see mt76usb_io_clear(). */
inline void     mt_io_clear(struct mt7612u_dev *d) { mt76usb_io_clear(d); }
inline void     mt_io_restore(struct mt7612u_dev *d, unsigned v) { mt76usb_io_restore(d, v); }
inline unsigned mt_io_errors(struct mt7612u_dev *d) { return mt76usb_io_errors(d); }
#define  mt_set(d, a, v)   mt_rmw(d, a, v, v)
#define  mt_clear(d, a, v) mt_rmw(d, a, v, 0)
/* Poll until (rr(addr) & mask) == val against a wall-clock deadline: what
 * this backend's call sites were measured with (mt76usb_poll_deadline).
 * 1 on success, 0 on timeout. */
inline int      mt_poll(struct mt7612u_dev *d, uint32_t addr, uint32_t mask,
                        uint32_t val, int timeout_us)
{ return mt76usb_poll_deadline(d, addr, mask, val, timeout_us); }
inline int      mt_vendor_req(struct mt7612u_dev *d, uint8_t req, uint8_t type,
                              uint16_t val, uint16_t idx, void *buf, size_t len)
{ return mt76usb_vendor_req(d, req, type, val, idx, buf, len); }
/* Two 16-bit halves, as mt76u_single_wr(). Used for the FCE DMA regs. */
inline void     mt_wr_copy(struct mt7612u_dev *d, uint32_t offset, const void *data, int len)
{ mt76usb_wr_copy(d, offset, data, len); }
inline void     mt_single_wr(struct mt7612u_dev *d, uint8_t req, uint16_t off, uint32_t val)
{ mt76usb_single_wr(d, req, off, val); }
inline int      mt_bulk(struct mt7612u_dev *d, uint8_t ep, void *buf, int len,
                        int *xfered, unsigned timeout_ms)
{ return mt76usb_bulk(d, ep, buf, len, xfered, timeout_ms); }
inline int      mt_wait_for_mac(struct mt7612u_dev *d) { return mt76usb_wait_for_mac(d); }
inline void     mt_usleep(unsigned us) { mt76usb_usleep(us); }

/* --- mcu.c --- */
int mt_mcu_send(struct mt7612u_dev *d, int cmd, const void *data, int len, int wait_resp);
int mt_mcu_function_select(struct mt7612u_dev *d, int func, uint32_t val);
int mt_mcu_set_radio_state(struct mt7612u_dev *d, int on);
int mt_mcu_calibrate(struct mt7612u_dev *d, int type, uint32_t param);
int mt_mcu_load_cr(struct mt7612u_dev *d, uint8_t type, uint8_t temp, uint8_t ch);
int mt_mcu_set_channel(struct mt7612u_dev *d, uint8_t ch, uint8_t bw, uint8_t bw_index, int scan);
int mt_mcu_init_gain(struct mt7612u_dev *d, uint8_t ch, uint32_t gain, int force);

/* --- fw.c --- */
int mt_fw_init(struct mt7612u_dev *d, const char *fw_dir);

/* --- eeprom.c --- */
void mt_get_rate_power(struct mt7612u_dev *d, struct mt_rate_power *t, int band);
void mt_get_power_info(struct mt7612u_dev *d, struct mt_tx_power_info *t,
                       uint8_t chan, int band);
void mt_read_rx_gain(struct mt7612u_dev *d, uint8_t chan, int band);
int mt_eeprom_init(struct mt7612u_dev *d);
uint16_t mt_ee(const struct mt7612u_dev *d, unsigned off);

/* --- init.c --- */
void mt_power_cycle(struct mt7612u_dev *d);
int mt_init_hardware(struct mt7612u_dev *d, const char *fw_dir);
/*
 * enable_rx is not a bool: the receiver must never come up with nothing
 * draining EP 4, and "1" was written at three call sites that had no drainer
 * yet.  Naming the drain source makes mt_mac_start() able to check.
 */
#define MT_RX_DRAIN_NONE 0   /* TX only */
#define MT_RX_DRAIN_RING 1   /* the async ring is already draining - asserted */
#define MT_RX_DRAIN_SYNC 2   /* caller drains with mt_rx_one() on this thread */
int mt_mac_start(struct mt7612u_dev *d, int enable_rx);
/* Drain EP 4: reads until an empty read, any error (a timeout included), or
 * *reads_left reads (64 when reads_left is null), decrementing *reads_left per
 * read. Returns the bytes drained; a timed-out read reporting a full buffer is
 * not counted (see the definition). */
inline size_t mt_rx_flush(struct mt7612u_dev *d, int *reads_left = nullptr)
{ return mt76usb_rx_flush(d, reads_left); }
int mt_mac_stop(struct mt7612u_dev *d);
/*
 * Silence the receiver while leaving TX up. Must run BEFORE the EP 4 ring is
 * cancelled: mt_async_stop() reaps the ring first and mt_mac_stop() does not
 * clear ENABLE_RX until after its own mt_rx_flush() and TX-idle wait, so the
 * teardown otherwise reproduces exactly the undrained-receiver window that
 * mt_mac_start() refuses to create - at the end of every session.
 */
void mt_mac_rx_disable(struct mt7612u_dev *d);

/* --- tx.c --- */
uint16_t mt_tx_rate_word(const struct mt7612u_tx_rate *r);
/* ieee80211_hdrlen(), ported. Shared by TX (where to insert the L2 pad) and
 * RX (how many bytes to move when folding it back out) - they must agree. */
int mt_hdrlen_from_fc(const uint8_t *frame);
#define MT_TXOPT_RATE_LUT  0x01  /* set MT_TXWI_FLAGS_TX_RATE_LUT */
#define MT_TXOPT_AMPDU     0x02  /* AMPDU flag + density + BA window */
#define MT_TXOPT_QSEL_MGMT 0x04  /* mt76 uses MT_QSEL_MGMT for aggregated TX */
#define MT_TXOPT_BEACON    0x08  /* HW timestamp (FLAGS_TS) + HW sequence (ACK_CTL_NSEQ) */
#define MT_TXOPT_TXS       0x10  /* non-zero txwi pktid: file a MT_TX_STAT_FIFO entry */
/* The pktid MT_TXOPT_TXS writes. The status FIFO echoes it in
 * MT_TX_STAT_FIFO_EXT_PKTID, which is how a reader tells its own entries from
 * anyone else's. By default MT_TXS_PKTID (mt76's MT_PACKET_ID_NO_SKB); a
 * caller that must tell its OWN batches apart (the bring-up txs gate, one
 * pktid per arm) passes MT_TXOPT_PKTID(id) alongside MT_TXOPT_TXS. Keep ids
 * in mt76's range, 1..127: 0 means "no status" and bit 7 is mt76's
 * MT_PACKET_ID_HAS_RATE. */
#define MT_TXS_PKTID       1
#define MT_TXOPT_PKTID(id)    (((unsigned)(id) & 0x7fu) << 8)
#define MT_TXOPT_PKTID_GET(o) (((unsigned)(o) >> 8) & 0x7fu)
int mt_tx_build(struct mt7612u_dev *d, uint8_t *buf, size_t bufsz,
                const void *frame, size_t len,
                const struct mt7612u_tx_rate *rate, uint8_t wcid, unsigned opts,
                int next_vld, int trailer);
int mt_tx_raw(struct mt7612u_dev *d, const void *frame, size_t len,
              const struct mt7612u_tx_rate *rate, uint8_t wcid, unsigned opts);
/* 0 once the entry's address reads back, -1 otherwise. */
int  mt_wcid_setup(struct mt7612u_dev *d, uint8_t idx, const uint8_t *mac);

/* --- beacon.c --- */
/* Static reserved-page beacon. mt_beacon_init() prepares the beacon engine
 * (offsets, bypass, sync) once; mt_beacon_write() loads slot 0; mt_beacon_set_enable()
 * arms or disarms auto-TX. No pre-TBTT host work - the MAC beacons on its own. */
void mt_beacon_init(struct mt7612u_dev *d);
int  mt_beacon_write(struct mt7612u_dev *d, const void *frame, size_t len,
                     const struct mt7612u_tx_rate *rate);
int  mt_beacon_set_enable(struct mt7612u_dev *d, int on, unsigned interval_tu);
/* Publish the AP's BSSID in APC slot `idx` so the MAC matches and auto-ACKs
 * frames addressed to the BSS. mac_setaddr() zeroes every slot at init.
 * Returns 0 on success, -1 if either half of the address failed to program. */
int mt_ap_set_bssid(struct mt7612u_dev *d, uint8_t idx, const uint8_t *addr);

/* --- radiotap.c --- */
int mt_radiotap_parse(const uint8_t *buf, size_t len, struct mt7612u_tx_rate *r);

/* --- async.c --- */
struct mt_async_stats {
	uint64_t tx_submitted, tx_done, tx_err, rx_frames, rx_err, rx_invalid;
	uint64_t rx_dropped;
	int tx_inflight;   /* submitted bulk transfers not yet completed */
};
void mt_async_stats(struct mt7612u_dev *d, struct mt_async_stats *out);
void mt_async_note_invalid(struct mt7612u_dev *d);
/* The parse/deliver pair the shared ring calls; exposed for the ring
 * selftest (tests/mt7612u_rx_ring_selftest.cpp). */
extern const struct mt76usb_rx_ops mt_rx_ops;
int  mt_async_start(struct mt7612u_dev *d, mt7612u_rx_cb cb, void *user);
/* 0, -1 when the ring had to be leaked, MT76USB_RING_STOP_REFUSED from the
 * RX callback. */
int  mt_async_stop(struct mt7612u_dev *d);
int  mt_async_tx_submit(struct mt7612u_dev *d, const uint8_t *buf, int len,
                        int nframes);

/* --- rx.c --- */
#define MT_RX_PARSE_INVALID MT76USB_RX_INVALID  /* mt_rx_parse: the rate word's PHY is invalid */
int mt_rx_parse(struct mt7612u_dev *d, uint8_t *buf, int n,
                const uint8_t **frame, struct mt7612u_rx_info *info);
int mt_rx_one(struct mt7612u_dev *d, uint8_t *buf, int bufsize,
              const uint8_t **frame, struct mt7612u_rx_info *info,
              unsigned timeout_ms);

/* --- phy.c / chan.c --- */
void mt_phy_set_rxpath(struct mt7612u_dev *d);
void mt_phy_set_txpower(struct mt7612u_dev *d, int band);
int  mt_tssi_enabled(struct mt7612u_dev *d);
int8_t mt_tx_get_max_txpwr_adj(struct mt7612u_dev *d,
                               const struct mt7612u_tx_rate *r);
int8_t mt_tx_get_txpwr_adj(struct mt7612u_dev *d, int8_t txpwr, int8_t max_adj);
void mt_phy_set_txdac(struct mt7612u_dev *d);
int  mt_set_channel(struct mt7612u_dev *d, uint8_t chan, uint8_t bw);
int  mt_set_channel_ex(struct mt7612u_dev *d, uint8_t chan, uint8_t bw, int fast);
int  mt_chan_group(uint8_t chan, uint8_t bw, uint8_t *hw_chan,
                   uint8_t *bw_index, uint8_t *ch_group);

/*
 * The diagnostic plane, per docs/logging.md: stderr, one line of
 * `devourer [X] message` with X in T/D/I/W/E.
 *
 * The old macros broke that contract three ways. They used a private
 * `[mt7612u]` prefix rather than the documented one, so a consumer filtering
 * on level saw nothing; they emitted the text and its newline as two separate
 * stdio calls, so a line written from the libusb event thread could be split
 * by one from a caller; and they never flushed, so a piped reader could sit on
 * a full buffer while the device was mid-bring-up. mt_diag() formats the whole
 * line first and emits it with a single fwrite + fflush, which is what
 * src/Event.h does for the machine plane and for the same reason.
 */
void mt_diag(char level, const char *fmt, ...)
#if defined(__GNUC__)
	__attribute__((format(printf, 2, 3)))
#endif
	;
#define LOG(...)   mt_diag('I', __VA_ARGS__)
#define WARN(...)  mt_diag('W', __VA_ARGS__)
#define ERR(...)   mt_diag('E', __VA_ARGS__)

#endif
