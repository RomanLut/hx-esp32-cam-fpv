#ifndef IRADIO_H
#define IRADIO_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

#include "AdapterCaps.h"
#include "AmpduMode.h"
#include "DeviceConfig.h"
#include "AdapterHealth.h"
#include "RxQuality.h"
#include "SelectedChannel.h"
#include "ThermalStatus.h"
#include "TxReport.h"
#include <condition_variable>
#include <mutex>
#include "Sounding.h"
#include "TriggerTwt.h"
#include "TxCaps.h"
#include "TxMode.h"
#include "TxPower.h"
#include "TxStats.h"

/* Packet is the parsed-RX type handed to the RX callback. Forward-declared here
 * (a reference in the std::function signature needs only an incomplete type) so
 * the interface header stays light; the full definition lives in FrameParser.h. */
struct Packet;

using Action_ParsedRadioPacket = std::function<void(const Packet &)>;

/* One TX frame handed to send_packets: radiotap header + 802.11 MPDU, the
 * same buffer contract as send_packet. */
struct TxPacketView {
  const uint8_t *data;
  size_t len;
};

/* IRadio is the vendor-neutral radio contract used by the demos and the
 * WiFiDriver factory (CreateRadio returns one). Optional members are virtual
 * with not-ported defaults; the pure-virtual core is Init / InitWrite /
 * StartRxLoop / SetMonitorChannel / send_packet / GetSelectedChannel /
 * SetCcaMode.
 *
 * Realtek-specific members (phydm energy counters, EFUSE stability, the
 * crystal-cap trim, the canary register dump) live on IRtlRadio
 * (src/IRtlRadio.h), which every Realtek backend derives from; per-generation
 * research helpers (BB-debug-port reads, the 8814 queue poller, ...) live on
 * the concrete classes. Callers that need either level dynamic_cast down and
 * treat nullptr as "not available on this radio". */
class IRadio {
public:
  virtual ~IRadio() = default;

  virtual void Init(Action_ParsedRadioPacket packetProcessor,
                    SelectedChannel channel) = 0;
  virtual void InitWrite(SelectedChannel channel) = 0;

  /* Blocking RX worker loop. Assumes the chip is already brought up (a prior
   * Init or InitWrite on this device) — performs NO bring-up, channel set, or
   * beamforming arming. Runs on the CALLER's thread and returns once
   * StopRxLoop() is called or the global stop flag is set; it is restartable
   * after it returns. This is the piece that lets one process bring up once
   * (InitWrite) and then run TX and RX concurrently on the same claimed handle
   * — Init is the RX-only convenience wrapper (bring-up + StartRxLoop).
   *
   * WHICH THREAD THE CALLBACK RUNS ON IS BACKEND- AND MODE-SPECIFIC. In the
   * Realtek USB backends' default RxMode::Async ring it runs on the thread
   * that drives libusb's event handling; under RxMode::SpscFat it runs on the
   * ring's consumer thread; on the MT7612U it runs on the thread that called
   * StartRxLoop while a C-layer thread pumps libusb. Keep to the lock rule
   * below on every backend regardless: where the callback is not on the
   * event thread the deadlock does not form, but a callback parked on the
   * caller's lock still stalls the receive path behind it, and the mode is a
   * configuration detail a caller should not have to track. In the Async
   * case a synchronous USB transfer made from any other thread (every register
   * read or write behind a control call - SetStationIdentity, the TX-power
   * setters, SetMonitorChannel, ...) waits for that thread to come back out
   * of it. So never make a device call while holding a lock the callback
   * takes: the callback blocks on the lock, the call blocks on the callback,
   * and neither returns. The mechanism is libusb's: a synchronous transfer
   * completes only when some thread handles libusb events, and in the Async
   * case the thread that handles them IS the RX thread - which is inside the
   * callback, waiting for the caller's lock. How many transfers a call makes
   * only changes how often it loses the race: a call that makes almost none
   * hides the deadlock in testing rather than avoiding it. The same holds
   * inside a backend: a callback path that takes a lock some other thread
   * holds across USB I/O must try_lock rather than block. */
  virtual void StartRxLoop(Action_ParsedRadioPacket packetProcessor) = 0;

  /* Ask a running StartRxLoop to exit (sets a flag; the caller then joins
   * whatever thread runs StartRxLoop). Default no-op.
   *
   * A stop issued while Init() is still bringing the chip up is honoured:
   * Init returns without starting its loop.
   *
   * esp32-cam-fpv local patch (Jaguar1/2/3, RTL8733B, Kestrel, MT7612U): a
   * stop is sticky and one-shot. Init() and StartRxLoop() no longer clear a
   * stop issued before them as stale, so a stop that lands before Init(), or
   * between InitWrite() and StartRxLoop(), still makes the loop return and the
   * owner's join() cannot hang on a USB hot-unplug. The consequence: once
   * stopped, an object cannot run RX again; create a new device instead. */
  virtual void StopRxLoop() {}

  /* esp32-cam-fpv local patch: true from the moment bring-up is over and the RX
   * loop starts. Init() blocks for the life of that loop, so its caller cannot
   * see the end of bring-up, and a SetMonitorChannel() before it lands in the
   * middle of the chip's calibration. Bring-up takes 1.7 s on an Oculus Go and
   * longer over USB/IP, so no fixed delay is safe. */
  bool RxLoopStarted() const { return _rx_loop_started.load(); }

  virtual void SetMonitorChannel(SelectedChannel channel) = 0;

  /* Lean intra-band, same-bandwidth channel retune for hop/sweep dwells: the RF
   * channel switch only, skipping the per-rate TX-power loop and bandwidth
   * post-set a hop doesn't need (see docs/frequency-hopping.md). Generations
   * with a fast path override this (Jaguar1, Jaguar3 — both fall back to the
   * full path internally on a band change); the default is the full
   * SetMonitorChannel at the current width/offset, so callers may hop through
   * this unconditionally on any chip. `cache_rf` selects the cached-RF-write
   * variant where one exists (false = re-read per hop, for A/B measurement);
   * the default argument binds here, at the interface. */
  virtual void FastRetune(uint8_t channel, bool cache_rf = true) {
    (void)cache_rf;
    SelectedChannel c = GetSelectedChannel();
    c.Channel = channel;
    SetMonitorChannel(c);
  }

  /* Lean same-channel bandwidth switch between 20 MHz and 5/10 MHz narrowband —
   * the bandwidth analogue of FastRetune. On the chips that support it the
   * whole switch collapses to a single BB dword write, because across a
   * 20<->5/10 toggle the RF stays in 20 MHz mode and only the baseband ADC/DAC
   * re-clock register changes (everything else — RF bandwidth, MAC BW, TX
   * power, IQK — is invariant, so it is skipped). Generations with a fast path
   * override this; the default falls back to a full SetMonitorChannel at the
   * current channel/offset, so callers may use it unconditionally. */
  virtual void FastSetBandwidth(ChannelWidth_t bw) {
    SelectedChannel c = GetSelectedChannel();
    c.ChannelWidth = bw;
    SetMonitorChannel(c);
  }

  /* Force a flat absolute TXAGC index across all rates (the debug /
   * SDR-visibility knob — same knob as SetTxPowerIndexOverride, kept for
   * source compatibility; the override form has the explicit clear). NB this
   * is a REAL flat override on every generation now — it previously had three
   * divergent semantics (Jaguar1: pre-efuse fallback, silently ignored with
   * loaded EFUSE; Jaguar2: dead store; Jaguar3: flat reference). */
  virtual void SetTxPower(uint8_t power) {
    SetTxPowerIndexOverride(static_cast<int>(power));
  }

  /* --- Runtime TX-power control (see src/TxPower.h for the full model) ---
   *
   * THREADING CONTRACT: like every other control-plane entry point
   * (SetMonitorChannel, FastRetune, SetTxMode, Start/StopCwTone), these are
   * single-control-thread calls — invoke them from the thread that owns the
   * device's control plane, never concurrently with a channel set. Jaguar3
   * additionally serializes against its coex/thermal tick internally; on
   * Jaguar1/2 the USB-touching apply itself is the caller's to sequence.
   * GetTxPowerCaps and the cached (non-readback) part of GetTxPowerState are
   * safe from any thread. */

  /* Static capabilities of this family's TX-power knobs; supported=false on
   * the default (a generation without the API wired). */
  virtual devourer::TxPowerCaps GetTxPowerCaps() { return {}; }

  /* Adjust TX power RELATIVE to the efuse-calibrated per-rate table (or the
   * flat override when one is active) in quarter-dB. Quantized to the family
   * step and clamped to the caps range; returns the APPLIED qdB (0 when
   * unsupported), so a closed-loop controller knows exactly what moved.
   * Sticky: survives SetMonitorChannel (re-folded against the new channel's
   * table) and FastRetune (hop paths never rewrite TXAGC). Refused (returns
   * 0, logs) while a CW tone holds the chip — TXAGC does not modulate a bare
   * LO carrier. */
  virtual int SetTxPowerOffsetQdb(int qdb) {
    (void)qdb;
    return 0;
  }

  /* Force / clear the flat absolute TXAGC index: idx >= 0 forces it for all
   * rates (composes with the offset), idx < 0 reverts to the efuse per-rate
   * baseline. The primary knob — SetTxPower forwards here; a generation
   * without the API wired ignores it (caps.supported=false). */
  virtual void SetTxPowerIndexOverride(int idx) { (void)idx; }

  /* Program caller-supplied per-rate TXAGC diffs (signed qdB vs the
   * reference anchor) in place of the chip's default by-rate table.
   * std::nullopt clears back to the default. Applies live; persists across
   * SetMonitorChannel / FastRetune and override-set/clear (Runtime TX power
   * family contract). Returns false where unsupported (everything except
   * the 8822E). */
  virtual bool SetTxPowerRateDiffs(const std::optional<devourer::TxRateDiffsQdb>& diffs) {
    (void)diffs;
    return false;
  }

  /* Re-program the TX-power registers from the current knob state at the
   * CURRENT channel — the hook tests use to force a re-apply without moving
   * any knob. Returns false when unsupported or the chip isn't brought up. */
  virtual bool ReApplyTxPower() { return false; }

  /* Snapshot of the knob state + representative effective indices (register
   * readback where the family's TXAGC block is readable). */
  virtual devourer::TxPowerState GetTxPowerState() { return {}; }

  /* Chip thermal-meter snapshot (RF 0x42 family; efuse baseline where the
   * family wires one — see src/ThermalStatus.h). The PA-heating input of the
   * adaptive-link controller. Default returns an all-invalid reading. */
  virtual devourer::ThermalStatus GetThermalStatus() { return {}; }

  /* Per-chip TX capability report (see src/TxCaps.h): spatial streams, STBC /
   * LDPC / SGI support, max bandwidth — derived from the chip identity resolved
   * at construction. A caller (or send_packet) uses it to avoid requesting a
   * feature the silicon can't do (e.g. STBC on a 1T1R part, which produces a
   * frame that never decodes). Default returns supported=false. */
  virtual devourer::TxCaps GetTxCaps() { return {}; }

  /* Aggregate STATIC adapter-capability report (see src/AdapterCaps.h):
   * identity (chip name, generation, variant, transport, chip-id), TX/RX chain
   * counts, the composed TxCaps + TxPowerCaps, the supported channel-width set,
   * per-band tunable + characterized frequency spans, and the per-family
   * feature flags (per-packet TX power, narrowband, fast retune, per-chain
   * RSSI). Resolved at construction — safe from any thread and callable BEFORE
   * Init/InitWrite (the demos emit it as the `adapter.caps` event right after
   * CreateRadio). Default returns supported=false. */
  virtual devourer::AdapterCaps GetAdapterCaps() { return {}; }

  /* Best-effort live estimate of which RX chains are actually carrying signal
   * (see ActiveRxPaths in src/RxQuality.h) — derived from the per-frame
   * per-chain RSSI the frame parser fills, so it needs an RX loop running and
   * ambient traffic to mean anything. A chain whose mean RSSI sits far below
   * the strongest is reported inactive (a disconnected/blocked antenna, or a
   * software-masked path). Delta semantics like GetRxQuality: the window drains
   * on read. Default is an all-invalid snapshot; a generation with >=2 RX
   * chains overrides. NOT part of AdapterCaps, which is static. */
  virtual devourer::ActiveRxPaths GetActiveRxPaths() { return {}; }

  virtual bool send_packet(const uint8_t *packet, size_t length) = 0;

  /* Hardware ACK responder (src/AckResponder.h): program the port identity
   * (MACID/BSSID = `mac`, net_type = AP) so the MAC auto-ACKs — SIFS-timed,
   * zero host involvement — any unicast frame addressed to `mac`, while
   * monitor RX/injection continue unchanged. The reliable-unicast enabler:
   * a peer TXing to `mac` with normal ack-policy gets hardware
   * retransmissions until the ACK (its tx.report shows retries~0). `mac`
   * must be unicast (I/G clear). Retargeting hardware ACK behavior to a
   * caller-supplied address is opt-in only. Some implementations, notably
   * RTL8733B, may already respond for the initialization MAC. Returns false
   * when unsupported or when arm/verification fails; false is not proof of
   * passive state, so implementations log if rollback cannot be verified.
   * Clear is a non-throwing best effort to return net_type to No Link — and,
   * where clearing net_type does not end the measured response behavior, to
   * move the port identity off `mac` as well (see the RTL8733B and
   * Jaguar1/CHIP_8812 backends). Clear does not promise silence: a die that
   * matches MACID alone answers for whatever address is left programmed,
   * including the one MAC bring-up wrote. */
  virtual bool SetAckResponder(const devourer::MacAddr &mac) {
    (void)mac;
    return false;
  }
  virtual void ClearAckResponder() {}

  /* --- 802.11 infrastructure station (client) identity ---------------------
   *
   * Program the MAC for the STATION half of an infrastructure BSS: this
   * adapter is `own`, the AP it has joined is `bssid`. Arms whatever the
   * silicon needs to receive that BSS's traffic addressed to `own` and to
   * auto-ACK it. `ClearStationIdentity` returns to the pre-arm state.
   *
   * WHY THIS IS NOT SetAckResponder(bssid). The two look interchangeable and
   * are not, at least on MT7612U, where the auto-response engine matches
   * address 1 against the port identity register. Arming an ACK responder
   * there *retargets* that register, so `SetAckResponder(bssid)` on a station
   * would move the port identity to the AP's address and break ACK for the
   * station's own traffic - the exact opposite of what a station needs. A
   * station's port identity is its OWN address, which is where MAC bring-up
   * already leaves it, so a correct implementation on that part must write
   * the BSSID somewhere else and leave the port identity alone. Backends
   * where one register genuinely serves both may implement this in terms of
   * the other; they must not assume it.
   *
   * ORDERING. Call after the RX loop is running, not before. This is not a
   * style preference: a backend may program the receive filter when the RX
   * loop starts and overwrite anything an earlier call wrote (MT7612U's RX
   * loop start rewrites the filter, though it keeps an armed station's - see
   * Mt7612uRadio::SetStationIdentity). An implementation that
   * cannot detect being called too early must say so at its declaration;
   * one that can should refuse and log rather than arm something that will
   * be silently undone.
   *
   * `own` and `bssid` must both be unicast (I/G clear) and must differ.
   * Returns false when unsupported, when the arguments are refused, or when
   * the arm cannot be read back. As with SetAckResponder, false is not proof
   * of passive state: an implementation that cannot verify its own rollback
   * logs that rather than claiming it. Clear is a non-throwing best effort
   * and does not promise the MAC stops responding - a die that matches on an
   * address alone will answer for whatever address is left programmed.
   *
   * A LATER PORT-0 CLAIMANT IS BACKEND-SPECIFIC, and a caller must not assume
   * either rule. SetAckResponder, ClearAckResponder and StartBeacon all want
   * the same port identity a station holds. A backend may REFUSE them while a
   * station is armed (return false, station stays armed), or let them proceed
   * and drop the station arm. The MT7612U does the latter: a verified move of
   * the port identity drops the station arm with a WARN (a write that leaves
   * it where it was drops nothing; a StartBeacon that fails and unwinds it
   * back restores the arm), SetAckResponder returns true,
   * and the station stops being acknowledged until it is re-armed - and under
   * the managed receive filter stops receiving too (measured there: reception
   * goes to zero). So after any of those calls on a live station, re-check
   * the station arm (re-arm, or ClearStationIdentity) rather than inferring
   * it from the call's return value.
   *
   * TRANSMISSION IS NOT PART OF THE ARM. This covers what the MAC receives
   * and acknowledges. A station's own unicast (management, EAPOL, data) must
   * request an ACK in its radiotap - build_stream_radiotap(mode, false),
   * the no_ack argument; the default stream radiotap is NOACK, which only the
   * MT7612U reads (RadiotapBuilder.h) - and the Realtek hardware retransmits
   * an unacknowledged unicast frame DeviceConfig::tx.retry_limit times,
   * whatever that flag says, with a default of 0. A station
   * session sets a nonzero limit explicitly; left at the default it sends
   * each unicast frame once.
   *
   * Gate this on AdapterCaps::station_mode_ok rather than on a nullptr check;
   * the default here returns false for every backend that has not ported it,
   * which is all of them until a backend says otherwise. */
  virtual bool SetStationIdentity(const devourer::MacAddr &own,
                                  const devourer::MacAddr &bssid) {
    (void)own;
    (void)bssid;
    return false;
  }
  /* Returns whether the pre-arm state was restored AND verified. On a
   * backend whose arm wrote nothing there is nothing to undo and this is
   * trivially true; on one that moved a filter or a MACID, a false return is
   * the only way a caller learns the rollback could not be confirmed - the
   * same contract SetAckResponder's clear half carries. It is not `void` for
   * exactly that reason: a void clear would make an unverifiable rollback
   * unreportable on the backends where rollback is real.
   *
   * The not-ported default returns TRUE: its SetStationIdentity arms nothing,
   * so there is nothing to undo - the "trivially true" case above. A false
   * here would report an unverified rollback for a port nothing touched. */
  virtual bool ClearStationIdentity() { return true; }

  /* 802.11 A-MPDU TX mode (src/AmpduMode.h): the first-class bundle of the
   * recipe the spike + pacing sweep proved on-air. When enabled, every data
   * frame is marked aggregatable (data QSEL + AGG_EN + MAX_AGG_NUM +
   * AMPDU_DENSITY, and — for the no-BlockAck-peer broadcast case — a per-frame
   * retry limit of 0), and the call programs the MAC aggregate-fill timer +
   * burst-mode gate live (the pacing that gates net goodput). Amortizes one
   * PHY preamble over many MPDUs: +30% on-air goodput at MCS7/20, more at
   * higher rates. The caller must keep the TX queue fed deep enough for the
   * MAC to aggregate (send_packets with enough in flight). Off keeps every TX
   * byte-identical. Returns false where unsupported (USB HalMAC + Jaguar1;
   * PCIe not wired). The lower-level DEVOURER_TX_QSEL / DEVOURER_TX_AMPDU
   * spike knobs still compose on top for register-level experimentation. */
  virtual bool SetAmpduMode(const devourer::AmpduMode & /*mode*/) {
    return false;
  }
  virtual void ClearAmpduMode() {}
  virtual devourer::AmpduMode GetAmpduMode() { return {}; }

  /* 802.11ax trigger-based UL + TWT (src/TriggerTwt.h) — the standards-native
   * scheduled, contention-free UL access. Kestrel (RTL8852) only: the AP airs
   * an HE Trigger frame that grants each STA a resource unit and a start time
   * (SIFS after the trigger), and the STA MAC fires its UL-OFDMA TX at that
   * instant in hardware. Every method returns false where unsupported (the
   * Jaguar generations have no HE trigger/TWT firmware surface). */

  /* Air one HE Basic Trigger (UL-OFDMA grant) via the firmware F2P command. */
  virtual bool SendTrigger(const devourer::TriggerConfig & /*cfg*/) {
    return false;
  }

  /* Create/modify a TWT agreement (wake window, interval, absolute target-wake
   * TSF); TeardownTwt deletes it. The AP owns the timetable. */
  virtual bool ConfigureTwt(const devourer::TwtConfig & /*cfg*/) { return false; }
  virtual bool TeardownTwt(const devourer::TwtConfig & /*cfg*/) { return false; }
  /* Bind/unbind a STA (macid) to a TWT config (add/del/terminate/...). */
  virtual bool TwtBindSta(const devourer::TwtStaAct & /*act*/) { return false; }

  /* Program the fw-autonomous trigger cadence inside a TWT service period
   * (TWT-OFDMA). Returns false where the fw lacks the (non-canonical) command —
   * ConfigureUlOfdma is the canonical fallback. */
  virtual bool ConfigureTwtOfdma(const devourer::TwtOfdmaConfig & /*cfg*/) {
    return false;
  }

  /* Program the production UL-OFDMA scheduler table (UL_FIXINFO). With
   * mode=tf_periodic the fw airs Triggers autonomously at the configured
   * interval — the transport-independent scheduled-UL primitive. */
  virtual bool ConfigureUlOfdma(const devourer::UlOfdmaConfig & /*cfg*/) {
    return false;
  }

  /* Register an associated peer STA (a scheduled-UL client): its macid + ADDR_CAM
   * so a Trigger's per-user grant scores against it. `peer_mac` is the STA's
   * address, `addr_cam_idx` must be unique per peer. The AP-side companion to
   * SendTrigger/ConfigureUlOfdma for the end-to-end UL path. Returns false where
   * unsupported. */
  virtual bool RegisterPeerSta(const uint8_t /*peer_mac*/[6], uint8_t /*macid*/,
                               uint8_t /*addr_cam_idx*/) {
    return false;
  }

  /* Register an associated HE STA (macid) as a beamformee to sound: program its
   * per-STA CSI/bf params (nc/nr/ng/cb/cs) + the sounding-status/CSI-buffer maps
   * so a BFRP to it solicits a decodable compressed-beamforming report. The
   * AP-side companion to StartSounding. Returns false where unsupported. */
  virtual bool RegisterBeamformee(const uint8_t /*peer_mac*/[6], uint8_t /*macid*/,
                                  uint8_t /*addr_cam_idx*/,
                                  const devourer::StaBfCaps & /*bf*/) {
    return false;
  }

  /* Drive one HE sounding: hand the fw the NDPA -> NDP -> BFRP descriptor set (a
   * BFRP is an 802.11ax Trigger-frame variant) to build and air, soliciting the
   * beamformee's report as a hardware-scheduled HE TB PPDU (RxAtrib.ppdu_type ==
   * 10). Measured: the shipped client NIC firmware accepts the H2C but does not
   * air the sequence (the fw sounding-transmit engine is AP-firmware-only) — the
   * path that actually airs a Trigger on this firmware is host-injection
   * (SendTrigger). Returns false where unsupported. See docs/he-trigger-ul.md. */
  virtual bool StartSounding(const devourer::SoundingConfig & /*cfg*/) {
    return false;
  }

  /* Batch TX: submit `count` frames (each buffer = radiotap header + 802.11
   * MPDU, the send_packet contract) in one call. With USB TX aggregation
   * enabled (DeviceConfig tx.usb_agg_max > 0) the USB generations pack
   * consecutive frames into shared bulk-OUT URBs (see src/TxAggPlan.h) — one
   * transfer per burst instead of one per frame, and the frames land in the
   * TXDMA back-to-back. The default (and the PCIe / agg-off behaviour) is a
   * plain send_packet loop, so callers may use this unconditionally.
   * Semantics notes: a frame whose radiotap CHANNEL differs from the current
   * channel flushes the pending URB before the retune (per-packet hopping
   * stays radiotap-driven); a malformed frame is skipped. Returns the number
   * of frames successfully submitted. */
  virtual size_t send_packets(const TxPacketView *pkts, size_t count) {
    size_t ok = 0;
    for (size_t i = 0; i < count; ++i)
      if (pkts[i].data != nullptr && send_packet(pkts[i].data, pkts[i].len))
        ++ok;
    return ok;
  }

  virtual SelectedChannel GetSelectedChannel() = 0;

  /* Per-unit hardware identity: the MAC address burned in the adapter's EFUSE —
   * the same value the vendor kernel driver programs into the netdev, and hence
   * the thing udev's predictable name `wlx<mac>` is derived from.
   *
   * Why this is on the interface at all: a consumer that keeps per-adapter state
   * (a measured TX-power curve, a calibration, anything tied to one specific
   * dongle) has to answer "is this the same physical adapter I measured last
   * time?" across a re-plug, a reboot and a port change. Neither key otherwise
   * available can answer it. A USB bus path identifies a *port*, not a device.
   * And the USB serial descriptor is not unique: on every RTL88x2 part measured
   * it is the constant placeholder "123456", burned into the EFUSE a few bytes
   * from the MAC itself. Keying on it is worse than useless — two adapters in
   * one host would share state and silently apply each other's measurements.
   *
   * `out` receives the 6 bytes in wire order. Returns false where the EFUSE
   * value is unprogrammed/unreadable — and, on any generation, possibly before
   * Init/InitWrite: the EFUSE is only guaranteed readable on a brought-up chip,
   * and this accessor never powers the chip on as a side effect (Kestrel serves
   * the bring-up parse; the others fall back to a best-effort pre-init read
   * that degrades to false on an unpowered adapter). Callers must treat false
   * as "no stable identity available" rather than substituting a weaker one
   * silently; for a guaranteed answer on a programmed unit, ask after bring-up.
   * Implemented on every generation (per-chip offsets at each HAL's perm_mac /
   * efuse parse); the interface default stays false so a future generation
   * degrades gracefully rather than fabricating an identity. */
  virtual bool GetPermanentMacAddress(uint8_t /*out*/[6]) { return false; }

  /* Read the 64-bit hardware TSF (Timing Synchronization Function) timer — the
   * 802.11 MAC's free-running microsecond clock (REG_TSFTR). It runs off the
   * chip's crystal and is latched into every RX descriptor at receive
   * (rx_pkt_attrib::tsfl, the low 32 bits), so it is a precise, host-jitter-free
   * timing reference for multi-radio sync / TDOA / scheduled bursts. Returns 0
   * where unsupported (default, and the RTL8733B). Over USB a failed read
   * throws std::ios_base::failure on every backend that implements it; a PCIe
   * register read cannot report failure at all (src/RtlTsf.h). NB: a register read is a control transfer — calling
   * it concurrently with a heavy RX bulk-IN load can race (catch the
   * exception). */
  virtual uint64_t ReadTsf() { return 0; }

  /* Write the 64-bit MAC TSF (REG_TSFTR). Sets the free-running microsecond clock
   * — the primitive for TSF *adoption* (a slave slewing its clock onto the
   * master's, so its per-frame `tsfl` reads in the master's timebase). The
   * counter keeps running, so a read-add-write shifts by an approximate delta (a
   * control loop absorbs the read→write latency). NOTE: on Jaguar2/3 this moves
   * the reported TSF (and the beacon-body timestamp) but NOT the beacon TBTT
   * air-time — a separate per-port timer drives the TBTT (bench-proven). On
   * Jaguar1 the TBTT is recorded as hardware-locked to the TSF grid
   * (PinBeaconTbtt, bench on all three dies), so expect a write there to move
   * an active beacon's TBTT with it — on Kestrel over PCIe that is measured on
   * air (the TBTT follows the write within one beacon); neither that nor whether the beacon keeps
   * airing without the steer's re-download was measured through this call. To
   * steer the hardware-timed beacon (the uplink timing-advance actuator) use
   * AdjustBeaconTiming.
   *
   * Two questions, two answers. Whether this part HAS a standalone TSF write is
   * static: AdapterCaps::tsf_write_ok, resolved at construction — check it once
   * rather than inferring it from a return value. The return value is per call:
   * true when the transport accepted the write (backend-specific; the Realtek
   * rule, including the PCIe readback, is devourer::write_tsftr in
   * src/RtlTsf.h), false when it did not OR when tsf_write_ok is false (the
   * default here). So on a tsf_write_ok part, false is a transport failure and
   * the counter may be half-updated: read back, and retry only while the device
   * is still present - a device that has gone reports false on every call. True
   * is not a byte-for-byte proof either: the counter keeps running, so a caller
   * that needs certainty reads back. Per-backend state and the measured readbacks:
   * docs/time-distribution.md. */
  virtual bool WriteTsf(uint64_t tsf) { (void)tsf; return false; }

  /* Read the port TSF and a free-running µs counter that WriteTsf never
   * moves, back to back (Kestrel: R_AX_FREERUN_CNT). tsf - freerun is then the
   * TSF's exact offset, including every step ever applied, so a controller
   * that steps the TSF can fit its reference against the free-running counter
   * instead of booking the steps it believes it applied (a read-add-write lands
   * a few µs off, varying with host scheduling). The two reads are a few MMIO
   * reads apart, which is a constant bias. False where unsupported (default). */
  virtual bool ReadTsfAndFreeRun(uint64_t &tsf, uint64_t &freerun) {
    (void)tsf;
    (void)freerun;
    return false;
  }

  /* Load a beacon into the beacon reserved-page + enable the MAC beacon function,
   * so the chip AUTO-TRANSMITS it at each TBTT — hardware-timed and
   * hardware-TSF-stamped (the MAC inserts the live 64-bit TSF into the beacon
   * timestamp at TX), fully host-jitter-free. `beacon` is a full 802.11 beacon
   * MPDU (a leading radiotap header, if present, is stripped); addr2/addr3 set
   * the port MAC/BSSID. `interval_tu` is the beacon interval in TU (1 TU =
   * 1024 µs). One call suffices — the hardware beacons indefinitely. Implemented
   * on all three generations (Jaguar2/3: HalMAC reserved-page download;
   * Jaguar1 incl. the 8814A: the pre-HalMAC BCNQ-boundary store bracket —
   * note the 8814A's stored beacon airs with the 802.11 sequence pinned at 0,
   * kernel rtw88 parity). See docs/time-distribution.md. */
  virtual bool StartBeacon(const uint8_t *beacon, size_t len,
                           int interval_tu) {
    (void)beacon; (void)len; (void)interval_tu;
    return false;
  }

  /* Replace the ACTIVE beacon's content in place — the dynamic-grant delivery
   * primitive (a scheduled MAC carries its DCI-style grant map in the beacon
   * body). Same buffer contract as StartBeacon (a leading radiotap header is
   * stripped; the raw 802.11 MPDU lands in the reserved page); the beacon
   * interval, TBTT phase and port identity are NOT touched — changing
   * addr2/addr3 mid-flight is unsupported (the port registers keep the
   * StartBeacon identity). Requires an active StartBeacon; returns false
   * otherwise. Rides the same reserved-page re-download the TBTT steers use,
   * so the cost bound is the steer's: at most one skipped beacon per update
   * while the valid latch re-arms, and the swap is NOT atomic versus TBTT (a
   * beacon airing during the download may still carry the previous content).
   * Measured per-generation skip/latency numbers: docs/scheduled-mac.md. */
  virtual bool UpdateBeaconPayload(const uint8_t *beacon, size_t len) {
    (void)beacon; (void)len;
    return false;
  }

  /* Stop the hardware beacon: EN_BCN_FUNCTION off + net_type back to No Link.
   * The chip beacons AUTONOMOUSLY once StartBeacon arms it — killing the host
   * process does NOT silence it (bench-bitten: a killed probe's beacon kept
   * airing and contaminated the next test's witness) — so any beaconing
   * session that ends without a device power-cycle must call this. Idempotent;
   * returns false when no beacon was active. Jaguar1 additionally reads back
   * its three stop controls and returns false if any remains active; that
   * failure must be retried (or followed by hardware shutdown) before its
   * shared port is reused. */
  virtual bool StopBeacon() { return false; }

  /* Random backoff for the hardware beacon (default true: the vendor EDCA,
   * which spreads each beacon over AIFS + 0..CW slots after its TBTT so that
   * uncoordinated co-channel APs don't collide on every beacon). false makes
   * the departure deterministic: a fixed AIFS after the TBTT. That is right only
   * when co-channel cells' TBTTs are coordinated (staggered by a schedule, as
   * a scheduled RAN does) — two uncoordinated APs with the backoff off and
   * coinciding TBTTs collide every beacon. Persists until changed, including
   * across a re-init. Check AdapterCaps::beacon_backoff_ctl; returns false where
   * unsupported (default). */
  virtual bool SetBeaconBackoff(bool random) {
    (void)random;
    return false;
  }

  /* Disable / restore the MAC carrier-sense gate that defers TX — both primary
   * CCA (0x520[14], carrier-sense of a decodable preamble) and EDCCA (0x520[15],
   * energy detect). With it off the MAC does not defer TX to a busy channel, so
   * injected/beacon TX punches through co-channel traffic instead of backing off:
   * a TBTT beacon airs exactly on schedule (the sub-µs hardware-beacon downlink,
   * master-owns-the-channel), and host-injected data holds its rate through a
   * co-channel transmitter. Measured on-air (Jaguar3, 8822EU/8812CU): monitor
   * injection otherwise defers ~40-60% to a co-channel 802.11 flooder; clearing
   * the gate recovers ~1.5-2.2x, back to ~90% of the unimpeded rate
   * (tests/dis_cca_tx_onair.sh). The energy bit [15] alone is null
   * against a decodable preamble — the primary-CCA bit [14] is what recovers the
   * inject path. This is the MAC-gate only; the vendor's BB CCA-off writes are
   * NOT applied (they deafen the RX). Also DEVOURER_DIS_CCA at construction.
   *
   * Pure virtual: every generation implements or loudly refuses — a silent
   * no-op here reads as "carrier-sense changed" to the caller. Default
   * state on Jaguar1/2/3 is carrier-sense + EDCCA ENABLED (Jaguar1 programs
   * its BB EDCCA thresholds at bring-up — its init table parks them at
   * never-trigger); Kestrel's TX path keeps the gates cleared because
   * carrier-sense TX 103-stalls without the un-ported IQK/DPK cal
   * (perpetual-busy detectors) — it logs that loudly instead of
   * pretending. */
  virtual void SetCcaMode(bool disabled) = 0;

  /* Shift the next hardware beacon TBTT by `microseconds` (>0 = later/retard,
   * <0 = earlier/advance), quantized to whole TU (1 TU = 1024 µs). One-shot
   * REG_BCN_INTERVAL tweak: runs one beacon interval at (nominal + round(µs/1024))
   * TU then restores nominal, so the next TBTT — and the cadence thereafter —
   * shifts by that many TU. This is the beacon-timing / uplink timing-advance
   * actuator: on Jaguar2/3 WriteTsf moves the reported TSF but NOT the TBTT
   * air-time (a separate per-port timer drives it), whereas the interval tweak steers it
   * deterministically (the 802.11 IBSS/TSF-merge mechanism; bench-proven to the
   * microsecond). Requires an active StartBeacon. BLOCKS the caller ~one beacon
   * interval (the tweaked interval must latch and fire once before restore).
   * Returns the actual applied shift in µs (TU-quantized); 0 if no active beacon
   * or |microseconds| < 512. Jaguar3 and Jaguar2: the J2 beacon engine loses its
   * bcn-valid latch on any TBTT re-latch (bench-proven), so the J2 path follows
   * the steer with a reserved-page re-download of the retained beacon — one
   * skipped beacon per correction. On Jaguar1 the interval tweak is inert
   * (bench-proven on the 8821AU), so the TU-quantized shift rides the fine
   * TSF-toggle mechanism instead — which also moves the reported TSF, unlike
   * J2/J3. Base is a no-op. */
  virtual int32_t AdjustBeaconTiming(int32_t microseconds) {
    (void)microseconds;
    return 0;
  }

  /* Fine (sub-TU, microsecond-granular) variant of AdjustBeaconTiming. Shifts the
   * next beacon TBTT by `microseconds` (>0 = later/retard, <0 = earlier/advance)
   * by toggling the MAC beacon function off, shifting the port-0 TSF, and toggling
   * it back on so the TBTT counter re-derives from the shifted TSF. Unlike the
   * interval-tweak AdjustBeaconTiming (quantized to whole TU), this steers at
   * microsecond resolution — the µs-fine uplink timing-advance actuator. Note it
   * also shifts this port's reported TSF (and the beacon-body timestamp) by the
   * same amount, which is the intended behaviour for a UE advancing its own
   * timebase. The USB read→write latency adds a sub-ms offset (~0.5–1.2 ms) that
   * a closed timing-advance loop absorbs — the *resolution* is microseconds.
   * Requires an active StartBeacon; returns the applied shift in µs. All three
   * generations: the J2 and J1 beacon engines drop their bcn-valid latch on the
   * toggle, so those paths re-download the retained reserved-page beacon after
   * the re-latch — one skipped beacon per correction. The 8814A additionally
   * pulses DUAL_TSF_RST (its TBTT counter free-runs across the toggle), which
   * re-derives the grid ABSOLUTELY from the shifted TSF — each steer also
   * cancels accumulated drift, so the TBTT ends up TSF-locked. Base is a
   * no-op. */
  virtual int32_t AdjustBeaconTimingFine(int32_t microseconds) {
    (void)microseconds;
    return 0;
  }

  /* TSF-PRESERVING µs-fine TBTT actuator: pin the beacon TBTT so it fires at
   * TSF % interval == offset_us, WITHOUT disturbing the reported TSF.
   * AdjustBeaconTimingFine necessarily jumps the TSF (the TBTT re-derives from
   * a shifted TSF), which corrupts any controller whose phase estimate is a
   * fit against this port's TSF (ref = a·tsf + b — every steer breaks the
   * slope, and a high-authority loop chases the corrupted estimate into a
   * limit cycle; bench-observed on the 8821CE AP↔PTP loop). This variant does
   * the same shift + re-latch, then immediately writes the TSF back onto its
   * original timeline — a bare TSF write does not move the TBTT (bench-proven),
   * so the steered TBTT phase survives while the clock the loop reads stays
   * continuous. The residual TSF discontinuity is one register-write latency:
   * ~µs over PCIe MMIO, ~0.5–1 ms over USB (so on USB this only pays off for
   * steers larger than that).
   *
   * ABSOLUTE semantics (unlike the incremental AdjustBeaconTimingFine): each
   * call re-pins the TBTT to the TSF grid, so consecutive calls don't
   * accumulate, and a PTP-disciplined TSF drags the pinned TBTT with it
   * between corrections — the fit-free discipline pattern. Requires an active
   * StartBeacon; returns the applied offset (normalized into the beacon
   * period), 0 if no active beacon.
   *
   * Per generation (all bench-proven): Jaguar2 — full support, ~10 µs TSF
   * disturbance over PCIe MMIO (8821CE; the AP↔PTP loop holds ~±1 µs with
   * it). Jaguar3 — full support over USB (~0.5–1.5 ms restore-write
   * disturbance; still far below a fine steer's full-magnitude jump).
   * Jaguar1 — offset 0 only (arm/re-derive): its TBTT is hardware-locked to
   * the TSF grid, so a nonzero TSF-preserving pin cannot hold (refused); the
   * flip side is that steering/disciplining the J1 TSF steers the TBTT with
   * it in hardware, no actuator needed. Kestrel (RTL8852CE, PCIe) — the same
   * model, measured on air: offset 0 is the native state, nonzero refused;
   * discipline via WriteTsf (tests/pcie_ptp_tsf_discipline.cpp). Base is a
   * no-op. */
  virtual int32_t PinBeaconTbtt(int32_t offset_us) {
    (void)offset_us;
    return 0;
  }

  /* Clean shutdown: halt TRX DMA and power the chip down to a re-enumerable
   * state (mirrors the kernel driver's card-disable on unbind). Call after the
   * RX/TX loop exits and BEFORE releasing/closing the USB interface, so the
   * adapter isn't abandoned with its USB core hung. Default no-op. */
  virtual void Stop() {}

  /* Runtime TX-mode default: the modulation/rate/BW/GI/FEC used when a frame's
   * radiotap carries no rate (per-packet radiotap always wins). Both chip
   * families implement it; default no-op keeps other impls unaffected. Without
   * it, a rate-less frame falls back to MGN_1M — e.g. an MCS7 flood would
   * silently go on-air at 1 Mbps. */
  virtual void SetTxMode(const devourer::TxMode & /*mode*/) {}
  virtual void ClearTxMode() {}

  /* Per-frame CCX TX reports (TxReport.h, DeviceConfig tx.report) handed to
   * the caller as they decode, in addition to the `tx.report` event. The sink
   * runs on whichever thread drains C2H for this generation (the RX worker,
   * or Jaguar3's coex thread), so it must be cheap and thread-safe; set it
   * before the RX/coex path starts. On the HalMAC dies a report's sw_define
   * is the tag IRtlRadio::NextTxReportTag() gave the frame, which is how a
   * caller joins a report to the frame it sent. An empty function clears it. */
  void SetTxReportSink(std::function<void(const devourer::TxReport &)> sink) {
    std::unique_lock<std::mutex> lk(_tx_report_sink_mu);
    _tx_report_sink = std::move(sink);
    /* Returns only once no earlier sink is still executing, so a caller may
     * destroy what its sink captured right after. Never call this from
     * inside the sink itself. */
    _tx_report_sink_cv.wait(lk, [this] { return _tx_report_inflight == 0; });
  }

  /* TX submission health snapshot (see TxStats.h) — the driver-side drop /
   * congestion signal an adaptive-link controller uses to detect a full TX FIFO
   * (a bulk-OUT TIMEOUT = recoverable back-pressure) vs a hard error. Counted at
   * the shared USB bulk-OUT layer, so every generation reports it. Default is an
   * all-zero snapshot. */
  virtual devourer::TxStats GetTxStats() { return {}; }

  /* Consolidated windowed RX link-quality snapshot (see RxQuality.h) — the
   * runtime feed a closed-loop adaptive-link controller reads instead of
   * scraping the demo's stdout. Fuses the per-frame RSSI/SNR/EVM aggregate the
   * device accumulates internally, a passive noise-floor estimate (rssi - snr,
   * the self-jamming signal), the frame-free FA/CCA/IGI energy, and the
   * LinkHealth verdict. Drains the window (delta semantics); on the Realtek
   * backends it consumes the same FA/CCA/IGI delta that IRtlRadio::GetRxEnergy
   * reads, so do not poll both on the same cadence. Default is an all-invalid
   * snapshot; each generation overrides. */
  virtual devourer::RxQuality GetRxQuality() { return {}; }

  /* Frame-free channel-occupancy snapshot (see ChannelBusy in RxSense.h) — the
   * vendor-NEUTRAL half of frame-free sensing, and the only energy evidence
   * src/chanmig/ and src/hopset/ can ask an arbitrary backend for. Busy
   * airtime (both silicon families count it in hardware) plus, where the
   * family has one, the share of energy above the receiver's own floor.
   *
   * Delta semantics: the window drains on read. On the Realtek backends this
   * is IMPLEMENTED BY GetRxEnergy(true), so GetRxEnergy, GetRxQuality and this
   * all consume the same counters — poll one of the three, not two.
   *
   * Cost is NOT symmetric across families: the Realtek path arms a ~2 ms CCX
   * measurement window and polls a ready bit at 1 ms granularity, while the
   * MediaTek path is two register reads. A caller written against the cheap
   * one will stall on the expensive one; this is a dwell-cadence call.
   *
   * The Realtek-only phydm detail (false-alarm classes, DIG/IGI, the NHM
   * histogram) stays on IRtlRadio::GetRxEnergy; this is its portable
   * reduction. Default is an all-invalid snapshot; a backend with a hardware
   * busy-airtime counter overrides. Advertised by AdapterCaps::busy_airtime_ok
   * — do NOT infer support from a successful dynamic_cast to IRtlRadio, which
   * was never a correct discriminator. */
  virtual devourer::ChannelBusy GetChannelBusy() { return {}; }

  /* Arm a busy-airtime window of `window_us` and read it later with
   * GetChannelBusy(), instead of taking whatever window the backend samples
   * on its own. Returns the window ACTUALLY armed in microseconds (the
   * hardware's granularity and limits clamp it, so a caller that needs to
   * know its own denominator reads the return value, not its request);
   * 0 means this backend cannot arm one and the caller should keep using the
   * sampled GetChannelBusy() path.
   *
   * Why it exists: the sampled path is a ~2 ms hardware window on Realtek,
   * which is a sample rather than a measurement of the caller's dwell. On a
   * 50 ms-on/450 ms-off interferer, one such read per 300 ms measured ZERO in
   * 55 of 71 windows and ~63% in the rest while frames were decoded in nearly
   * every window; the same load read 8.1-9.5% per second on the MediaTek
   * timers, which integrate. An armed window makes both families report busy
   * airtime over the CALLER's window instead of over whatever each backend
   * samples on its own — not an identical measurement: the Realtek window is
   * hardware-timed and counts receive-side deferral, the MediaTek one is the
   * host-measured arm-to-read gap and counts own TX. ChannelBusy::source,
   * ::window_us and ::own_tx_in_window carry those differences.
   *
   * Contract: arm where the caller resets its own counters, read at the end
   * of the dwell. A window is spoiled by an NHM read (IRtlRadio::GetRxEnergy
   * with with_nhm, which re-arms the shared CCX engine), by a retune, and by
   * reading before it has elapsed; the reading then comes back INVALID rather
   * than plausible-but-wrong.
   *
   * A window also does not outlive its hardware session: Stop() forgets it.
   * Without that a window armed before a teardown stays reachable afterwards
   * — by different mechanisms on different backends, so clearing whatever
   * flag guards the engine is not a substitute — and the next retune's note
   * stamps it Retuned, a reason earned by a session that no longer exists.
   * Measured on all four Realtek backends. The reading is invalid either
   * way, so what a missing reset costs is the REASON, which is the whole
   * point of the spoil field. A backend implementing this owes the reset;
   * the per-generation guides record how far each teardown goes.
   *
   * What the reset does NOT close: it forgets a window armed BEFORE the
   * teardown. Where nothing clears the flag the engine's own accessor gates
   * on, an arm issued AFTER Stop() still succeeds against a chip that has
   * been torn down — true of Jaguar1/2/3, whose gate is never cleared, and
   * not of the RTL8733B, whose Stop() clears it. Closing it everywhere is a
   * behaviour change on paths that flag also guards.
   *
   * A spoiled or completed window is consumed by
   * the read; a not-yet-elapsed one stays armed, so the caller reads again
   * at the end of its dwell instead of re-arming. Single control thread, like
   * every other control-plane entry point.
   *
   * On the Realtek USB backends a failed register read throws
   * std::ios_base::failure out of either call. A read that fails inside the
   * arm leaves nothing armed, so the caller re-arms rather than reads: with
   * nothing armed, GetChannelBusy falls back to its sampled path (a ~2 ms
   * reading, or none where that path is not ported). A
   * failed read of the window leaves it as it was. A failed write is not
   * reported at all, so an arm can succeed over an engine it did not fully
   * program. A poller catches, skips that window and carries on - rxdemo's
   * DEVOURER_RX_BUSY_MS thread is the reference (examples/common/poll_skip.h). */
  virtual uint32_t ArmChannelBusy(uint32_t window_us) {
    (void)window_us;
    return 0;
  }

  /* --- Adapter health (see src/AdapterHealth.h; examples/doctor is the
   * reference consumer; the EFUSE probe is on IRtlRadio) --- */

  /* Outcome of the most recent firmware download (populated during
   * Init/InitWrite). On Jaguar1 a failed FW boot does not abort bring-up —
   * this is the only place the failure is visible to a caller. */
  virtual devourer::FwBootStatus GetFwBootStatus() { return {}; }


protected:
  /* esp32-cam-fpv local patch: set by every backend's start_rx_loop(). */
  std::atomic<bool> _rx_loop_started{false};

  /* Emit the `tx.report` event and hand the report to the sink, if any. */
  void DeliverTxReport(devourer::EventSink &events, const devourer::TxReport &r,
                       const char *fmt) {
    devourer::emit_tx_report(events, r, fmt);
    std::function<void(const devourer::TxReport &)> sink;
    {
      std::lock_guard<std::mutex> lk(_tx_report_sink_mu);
      if (!_tx_report_sink) return;
      sink = _tx_report_sink;
      ++_tx_report_inflight;
    }
    sink(r);
    {
      std::lock_guard<std::mutex> lk(_tx_report_sink_mu);
      --_tx_report_inflight;
    }
    _tx_report_sink_cv.notify_all();
  }

private:
  std::mutex _tx_report_sink_mu;
  std::condition_variable _tx_report_sink_cv;
  int _tx_report_inflight = 0;
  std::function<void(const devourer::TxReport &)> _tx_report_sink;

};

#endif /* IRADIO_H */
