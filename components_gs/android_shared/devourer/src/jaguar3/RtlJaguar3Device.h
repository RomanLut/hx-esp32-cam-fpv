#ifndef RTL_JAGUAR3_DEVICE_H
#define RTL_JAGUAR3_DEVICE_H

#include <atomic>
#include <mutex>
#include <optional>
#include <thread>

#include "logger.h"
#include "CfoTracker.h"
#include "IRtlRadio.h"
#include "TxMode.h"
#include "RtlAdapter.h"
#include "StationArm.h"
#include "SelectedChannel.h"
#include "ChipVariant.h"
#include "HalJaguar3.h"
#include "LaCapture.h"
#include "RadioManagementJaguar3.h"
#include "PhydmRuntimeJaguar3.h"
#include "TxPktPwrBanks.h"

/* RtlJaguar3Device is the orchestrator for the Realtek "Jaguar3" 802.11ac family
 * — RTL8822CU, RTL8812EU, RTL8822EU. It is the Jaguar3 sibling of
 * RtlJaguarDevice (Jaguar1) and implements the same IRadio contract so the
 * demos and WiFiDriver factory treat both uniformly.
 *
 * Bring-up is ported from Realtek vendor source (rtl88x2cu/phydm/halrf):
 * power-on, firmware download, MAC/BB/RF config, IQK and DACK drive RX,
 * channel/bandwidth (incl. 5/10 MHz narrowband) and on-air TX. send_packet is
 * on-air; sustained continuous TX is kept alive by the coex runtime thread
 * (coex_runtime_loop) — see src/jaguar3/CLAUDE.md. */
class RtlJaguar3Device : public IRtlRadio {
public:
  RtlJaguar3Device(RtlAdapter device, Logger_t logger,
                   jaguar3::ChipVariant variant = jaguar3::ChipVariant::C8822C,
                   devourer::DeviceConfig cfg = {});
  ~RtlJaguar3Device() override;

  void Init(Action_ParsedRadioPacket packetProcessor,
            SelectedChannel channel) override;
  /* Blocking RX worker loop on an already-brought-up chip (see IRadio).
   * Init = bring-up + BFEE arm + StartRxLoop; a TX+RX caller (self-sounding
   * single-radio ground station) does InitWrite once, then runs this on its
   * own std::thread next to the TX loop. NB: for reliable RX the TX+RX intent
   * must be declared at InitWrite time (DEVOURER_TX_WITH_RX set) — InitWrite
   * then keeps the RX filters open and enables the RX path during bring-up.
   * On a plain TX-only bring-up this falls back to a best-effort retrofit
   * (filter re-open + enable_rx_path), which has proven unreliable on 8822E.
   * Takes over the bulk-IN endpoint from the coex thread's C2H drain for as
   * long as it runs. */
  void StartRxLoop(Action_ParsedRadioPacket packetProcessor) override;
  std::optional<uint8_t> NextTxReportTag() const override {
    if (!_cfg.tx.report) return std::nullopt;
    return static_cast<uint8_t>(_tx_rpt_tag.load(std::memory_order_relaxed) & 0xff);
  }
  void StopRxLoop() override { _rx_stop = true; }
  void SetMonitorChannel(SelectedChannel channel) override;
  /* Lean frequency-hop retune (Jaguar3 port of the Jaguar1 FastRetune — see
   * docs/frequency-hopping.md): the RF18 channel write inside its 3-wire
   * bracket + force-anapar + BB reset, with the channel-keyed constants (SCO,
   * TX DFIR, AGC table) written only when their bucket changes. Skips the
   * bandwidth block, RXBB, MAC BW/TXSC, and — in 5/10 MHz mode — preserves the
   * narrowband dividers, so fast hops keep the NB re-clock without re-running
   * the divider recipe. Falls back to the full set_channel_bwmode on a band
   * change. cache_rf selects the cached-RF18 variant (meaningful on the 8822c,
   * whose RF18 is a read-modify-write; the 8822e composes it from scratch).
   * Serializes on _reg_mu, so it is safe during an active TX session — the
   * sanctioned in-session hop primitive (unlike a bare SetMonitorChannel). */
  void FastRetune(uint8_t channel, bool cache_rf) override;
  void FastSetBandwidth(ChannelWidth_t bw) override;
  void InitWrite(SelectedChannel channel) override;
  bool send_packet(const uint8_t *packet, size_t length) override;
  /* Batch TX with USB aggregation (IRadio contract): with
   * cfg.tx.usb_agg_max > 1 consecutive frames are packed into shared bulk-OUT
   * URBs — one [txdesc][frame] block per frame, first descriptor carrying the
   * count in DMA_TXAGG_NUM (see src/TxAggPlan.h). Falls back to the per-frame
   * loop when the knob is off. */
  size_t send_packets(const TxPacketView *pkts, size_t count) override;
  /* Hardware ACK responder (IRadio contract; src/AckResponder.h). */
  bool SetAckResponder(const devourer::MacAddr &mac) override;
  /* The TX/beacon register witness — see the definition. Read-only; safe to
   * call on a chip whose transmitter has stopped, which is the whole point.
   * Serialized on _reg_mu against the coex runtime tick, so the dump is one
   * chip state. */
  void DumpChipState() override;
  bool GetTxQueuePages(uint16_t& free_pages, uint16_t& total_pages) override;
  uint32_t GetTxDmaStatus() override;
  bool HasTxDmaStatus() const override { return true; }
  bool SetWideTxIgiFloor(uint8_t floor) override;
  /* Serialized on _reg_mu against the coex runtime tick for the whole dump
   * (~1024 register reads, so it holds the tick off that long - a diagnostic
   * cost). */
  bool DumpMacRegisters() override;
  bool ReadPacketBuffer(int sel, uint32_t offset, uint8_t *out,
                        size_t n) override;
  void ClearAckResponder() override;
  /* Station identity (IRadio contract; src/StationArm.h): MACID = own,
   * BSSID = the AP, net_type = Infra, under _reg_mu, read back; Clear
   * restores and reads back the pre-arm MACID/BSSID/net_type. Refused until
   * Init/InitWrite has made its last port-0 write (_station_ready) and while
   * a beacon or an ACK responder owns port 0; while
   * armed, SetAckResponder, ClearAckResponder and StartBeacon are refused in
   * turn. Order-independent of the RX loop: StartRxLoop rewrites the RX
   * filters (0x06A0..0x06A4) and the BB RX path, no port-0 register. */
  bool SetStationIdentity(const devourer::MacAddr &own,
                          const devourer::MacAddr &bssid) override;
  bool ClearStationIdentity() override;
  /* A-MPDU TX mode (IRadio contract; src/AmpduMode.h). Programs the 8822C
   * aggregate-fill timer (0x455) under _reg_mu (serialized against the coex
   * thread) and records the descriptor state the TX path reads. */
  bool SetAmpduMode(const devourer::AmpduMode &mode) override;
  void ClearAmpduMode() override;
  devourer::AmpduMode GetAmpduMode() override { return ampdu_snapshot(); }
  devourer::TxStats GetTxStats() override { return _device.GetTxStats(); }
  SelectedChannel GetSelectedChannel() override;
  /* EFUSE MAC at logical 0x157 — captured during rtw_hal_init on 8822E (the
   * OTP is not reliably readable later), decoded on demand on 8822C. */
  bool GetPermanentMacAddress(uint8_t out[6]) override;
  uint64_t ReadTsf() override;
  bool WriteTsf(uint64_t tsf) override;
  /* StartBeacon is all-or-nothing from its first enabling write on
   * (net_type): a refused write rolls the arm back and returns false, a throw
   * rolls it back and rethrows. The rollback runs StopBeacon's disable
   * sequence (EN_BCN off, EN_BCNQ_DL off, net_type -> NoLink) and clears the
   * active-beacon record - a failed RE-arm stops the previous beacon too - so
   * UpdateBeaconPayload, the TBTT steers and PinBeaconTbtt refuse afterwards.
   * StopBeacon also disarms a touched-but-never-armed beacon, and returns
   * false (keeping it retryable) if a disable write is refused. The success
   * path writes the same registers in the same order as before the rollback
   * existed. */
  bool StartBeacon(const uint8_t *beacon, size_t len, int interval_tu) override;
  /* In-place beacon content swap (IRadio contract): a fresh
   * download_beacon_page; interval/TBTT/port identity untouched. */
  bool UpdateBeaconPayload(const uint8_t *beacon, size_t len) override;
  bool StopBeacon() override;
  int32_t AdjustBeaconTiming(int32_t microseconds) override;
  int32_t AdjustBeaconTimingFine(int32_t microseconds) override;
  /* TSF-preserving absolute TBTT pin (IRadio contract; the J2 pattern —
   * no reserved-page re-download needed on J3). */
  int32_t PinBeaconTbtt(int32_t offset_us) override;
  void Stop() override;

  /* Runtime TX-power control (IRadio contract; see src/TxPower.h).
   * Jaguar3 caps: 7-bit TXAGC reference, 0.25 dB (1 qdB) per step. The offset
   * shifts the per-path reference anchor (0x18e8/0x41e8 OFDM, 0x18a0/0x41a0
   * CCK) — the 0x3a00 per-rate diff table is offset-invariant, so a live step
   * is ~8 gated register writes (apply_tx_power_refs / a diffs-kept
   * set_tx_power_ref) under _reg_mu, serialized against the coex tick's
   * pwr_track (which RMWs the [7:0] thermal field of the SAME 0x18a0/0x41a0
   * dwords — field-disjoint, so thermal compensation and the offset compose).
   * A full SetMonitorChannel
   * re-folds the knobs against the new channel group's efuse refs (gated on a
   * knob being active); FastRetune never touches TXAGC. GetThermalStatus
   * reads RF 0x42[6:1] via the calibration impl (efuse baseline on the E,
   * first-read cold reference on the C). */
  devourer::TxPowerCaps GetTxPowerCaps() override;
  int SetTxPowerOffsetQdb(int qdb) override;
  void SetTxPowerIndexOverride(int idx) override;
  bool SetTxPowerRateDiffs(
      const std::optional<devourer::TxRateDiffsQdb> &diffs) override;
  bool ReApplyTxPower() override;
  /* Per-packet TX-power offset — session default. Programs a
   * hardware offset BANK (global 0x1e70 reg0/reg1, see TxPktPwrBanks.h) and
   * stamps its 2-bit selector into every TX descriptor's TXPWR_OFSET_TYPE, so
   * the per-frame power trim costs zero USB transfers once a bank holds the
   * value. A radiotap DBM_TX_POWER field overrides per packet (dB delta vs
   * the calibrated table, the Jaguar2 convention); up to two distinct
   * non-zero offsets are held in banks concurrently — a third evicts the
   * least-recently-used one (one masked 0x1e70 write). Offsets quantize to
   * cfg.tuning.txpkt_step_qdb (default 4 qdB = 1 dB — the vendor-stated bank
   * step; bench-pinned by tests/txpkt_pwr_ofset_onair.sh). Returns the
   * applied qdB after quantize/clamp. 0 clears the default (type-0 baseline).
   * Composes additively with SetTxPowerOffsetQdb (which moves the TXAGC
   * references themselves). */
  int SetTxPacketPowerOffsetQdb(int qdb);
  int SetXtalCap(int cap) override;
  int GetXtalCap() override { return _xtal_cap; }
  devourer::TxPowerState GetTxPowerState() override;
  devourer::ThermalStatus GetThermalStatus() override;
  /* Per-chip TX caps (IRadio): 8822C/8822E are 2T2R (STBC ok). */
  devourer::TxCaps GetTxCaps() override;
  /* Aggregate identity + radio + feature caps (IRadio). Composes GetTxCaps
   * / GetTxPowerCaps; identity from ChipVariant, transport from the adapter. */
  devourer::AdapterCaps GetAdapterCaps() override;
  /* Live per-chain RX-path activity (fed via _rxpaths in the RX loop). */
  devourer::ActiveRxPaths GetActiveRxPaths() override {
    return _rxpaths.snapshot();
  }
  /* Runtime TX-mode default — applied in send_packet when the radiotap carries
   * no rate. Without this the Jaguar3 TX path fell back to MGN_1M for rate-less
   * frames (so DEVOURER_TX_RATE/an MCS flood went on-air at 1 Mbps): the feature
   * was ported for Jaguar1 (RtlJaguarDevice) but not Jaguar3. */
  void SetTxMode(const devourer::TxMode &mode) override;
  void ClearTxMode() override;

  /* Realtek MP single-tone (CW carrier) — radiate a bare RF local-oscillator
   * carrier at the tuned channel center. Path A; Jaguar3 (rtl8822c / rtl8822e,
   * identical recipe). Unlike the older chips, Jaguar3's RF mode register (0x00)
   * is written through the HSSI 3-wire port (0x1808), NOT the direct BB->RF
   * window (which is read-only for RF 0x00), and the tone only radiates once the
   * BB/MAC TX path is keyed via PMAC (0x1d08/0x1e70) — see phydm_mp_set_single_
   * tone_jgr3 + phydm_set_pmac_txon_jgr3. `gain` is RF 0x00[4:0]. StopCwTone()
   * restores RF 0x00, re-enables CCA and disables the LO + PMAC. Serializes on
   * _reg_mu against the coex runtime thread. Idempotent. */
  void StartCwTone(uint8_t gain);
  void StopCwTone();

  /* Modulated continuous TX — sibling of StartCwTone. Engages the JGR3 hardware
   * continuous mode via the phydm PMAC packet generator: stop the normal TRX
   * (pause TX queues 0x522, disable OFDM/CCK CCA), define a legacy-6M PMAC packet
   * (L-SIG + rate + tx-info), enable PMAC (0x1d08) + TX-OFDM (0x1e70) + the
   * continuous hold (0x1ca4). Radiates a 100%-duty modulated OFDM carrier at 6M
   * (the SIG encoding is simplest for legacy OFDM; the stimulus rate is fixed at
   * 6M regardless of `mode`). Idle-hold; StopContinuousTx reverses it. Serializes
   * on _reg_mu against the coex thread. */
  void StartContinuousTx(const devourer::TxMode& mode);
  void StopContinuousTx();

  /* Frame-free RX energy / channel-busy snapshot (see RxSense.h). Jaguar3's
   * phydm DIG/FA machinery was never ported to devourer, but the 8822C/E BB has
   * the same facilities in a newer register space — OFDM/CCK CCA (0x2c08), CCK
   * FA (0x1a5c), OFDM FA (sum of 0x2d04/08/10/20/0c), IGI (0x1d70) — reset via
   * 0x1a2c + 0x1eb4[25]. Read-then-reset for a per-call delta; serialized on
   * _reg_mu against the coex runtime thread. The read side of the CW tone. */
  RxEnergy GetRxEnergy(bool with_nhm) override;
  uint32_t ArmNhmBusy(uint32_t window_us) override;
  NhmBusy ReadNhmBusy() override;

  /* Consolidated windowed RX link-quality snapshot (see RxQuality.h) — subsumes
   * GetRxEnergy. Fed per decoded frame in the RX loop via _rxq. On Jaguar3 the
   * noise-floor is the passive rssi-snr estimate (this generation has no
   * background DIG, so IGI is static and can't track the floor). */
  devourer::RxQuality GetRxQuality() override {
    return devourer::build_rx_quality(_rxq.snapshot(), GetRxEnergy(true));
  }

  /* dis_cca / EDCCA-disable investigation knob (DEVOURER_DIS_CCA). Writes the
   * vendor rtw_proc.c dis_cca recipe (MAC BIT_DIS_EDCCA 0x520[15] + EDCCA-mask
   * countdown 0x524[11], BB 0x1a9c[20]/0x1a14[9:8]/0x1d58[0xff8]); disabled=false
   * restores the inverse. Sticky across SetMonitorChannel; serialized on _reg_mu
   * against the coex tick. On IRadio: measured to collapse the hardware-beacon
   * downlink residual from ~472 µs to 0.39 µs on a crowded channel (the TBTT
   * beacon airs on schedule instead of after a CSMA backoff). */
  void SetCcaMode(bool disabled) override;
  /* The two gates independently — see IRtlRadio. */
  bool SetCcaGates(bool primary_disabled, bool edcca_disabled) override;
  bool GetCcaGates(bool &primary_disabled, bool &edcca_disabled) override;

  /* Adapter-health probes (see src/AdapterHealth.h). EFUSE probe is 8822C
   * only — the 8822E's OTP is not reliably readable post-bring-up by design
   * (HalJaguar3::cache_efuse_8822e), so probing it would flag healthy units;
   * 8822E returns supported=false. Serialized on _reg_mu against the coex
   * tick like every other register-touching entry point. */
  devourer::EfuseStability ProbeEfuseStability(int reads) override;
  devourer::FwBootStatus GetFwBootStatus() override {
    return _hal.fw_boot_status();
  }

  /* Research helper: one-shot LA-mode (phydm logic-analyzer) IQ capture into
   * the TX packet buffer — JGR3 dialect (0x1ce4/0x1cf4 engine, 0x1c3c
   * dbg-port mux), 128 KB window on both 8822C and 8822E. Serialized on
   * _reg_mu against the coex runtime tick. Blocking; see LaCapture.h for
   * the brick-risk caveats and the TX-quiesced contract. */
  devourer::LaResult la_capture(const devourer::LaParams &p);
  bool la_capture_wedged() const { return _la && _la->is_wedged(); }

  bool should_stop = false;

private:
  /* This generation's CCX map and register access, under its locks — see
   * IRtlRadio::with_ccx. Private: the base class calls it, nobody else. */
  bool with_ccx(const CcxFn &fn) override {
    /* Nothing to lend before bring-up: the BB is not programmed, and a
     * window armed against it would be forgotten by Init/InitWrite's reset. */
    if (!_brought_up)
      return false;
    std::lock_guard<std::mutex> reg(_reg_mu);
    std::lock_guard<std::mutex> ccx(busy_window_mutex());
    /* A CLM arm rewrites CCX dwords the busy-NHM recipe cache holds
     * (period low half, ctrl bit0): recompose it on the next ArmNhmBusy. */
    nhm_busy_forget();
    const Read32 rd = [this](uint16_t a) {
      return _device.rtw_read<uint32_t>(a);
    };
    const SetBb wr = [this](uint16_t a, uint32_t m, uint32_t v) {
      _device.phy_set_bb_reg(a, m, v);
    };
    fn(devourer::nhm_regs_jgr3(), rd, wr);
    return true;
  }
  /* Both Jaguar3 dies re-clock the baseband for 5/10 MHz. Caller holds
   * _reg_mu (with_ccx, GetRxEnergy, ArmNhmBusy). */
  unsigned ccx_tick_shift_now() override {
    return devourer::ccx_tick_shift(_channel.ChannelWidth);
  }

  /* Maps ChannelWidth_t to the devourer RX bw code (0/1/2 = 20/40/80 MHz),
   * for _rx_bw_code below. Explicit switch rather than a cast: the enum's
   * numeric values happen to line up today (CHANNEL_WIDTH_20/40/80 = 0/1/2)
   * but that is not a contract this code should rely on, and the narrowband
   * 5/10 MHz widths have no RX-bw-code equivalent (fold to 20). */
  static uint8_t channel_width_to_bw_code(ChannelWidth_t w) {
    switch (w) {
    case CHANNEL_WIDTH_40:
      return 1;
    case CHANNEL_WIDTH_80:
      return 2;
    default:
      return 0;
    }
  }

  /* Parse one send_packet-contract buffer (radiotap + 802.11) and build its
   * TXDMA block — 48-byte descriptor, pkt_offset×8 pad, frame — at `out`
   * (zeroed, sized desc + pad + frame by the caller). Performs the per-packet
   * radiotap CHANNEL retune and the NDPA-period accounting, exactly like
   * send_packet. Returns the block length, 0 on malformed input. Shared by
   * send_packet (pkt_offset=0) and the send_packets URB packer. `am` is the
   * caller's ONE snapshot of _ampdu, shared with peek_tx_qsel so a
   * SetAmpduMode between the peek and the build cannot change a frame's
   * queue mid-run. */
  size_t build_tx_block(const uint8_t *packet, size_t length, uint8_t *out,
                        uint8_t pkt_offset, const devourer::AmpduMode &am);
  /* The QSEL build_tx_block will stamp on this buffer, WITHOUT building it,
   * so send_packets can end a URB run at an endpoint change before anything
   * is built - build_tx_block has side effects (the CCX report tag, a
   * TX-power bank, a retune) that must run once per frame. Mirrors
   * build_tx_block's QSEL writes for the same `am`; change the two
   * together. */
  uint8_t peek_tx_qsel(const uint8_t *packet, size_t length,
                       const devourer::AmpduMode &am) const;
  /* The bulk-OUT endpoint ADDRESS a frame with this QSEL goes to: the
   * DeviceConfig tx.ep override (DEVOURER_TX_EP) when set - it wins for
   * send_packet and send_packets alike and does NOT change the descriptor's
   * QSEL - else the QSEL-derived endpoint (TxQueueMap.h), else the first
   * bulk-OUT endpoint. */
  uint8_t tx_ep_for_qsel(uint8_t qsel) const;
  uint8_t tx_ep_for_descriptor(const uint8_t *desc) const;
  /* One frame, one URB, one snapshot: send_packet's body, shared with
   * send_packets' single-frame fallbacks so they use the call's snapshot. */
  bool send_one(const uint8_t *packet, size_t length,
                const devourer::AmpduMode &am);
  /* Submit one already-built TXDMA block as its own URB on its own
   * descriptor's endpoint - no rebuild, so no second round of
   * build_tx_block's side effects. A block that lands on a bulk-size
   * multiple alone is re-padded off it first (repad_tx_block_8822c). */
  bool send_built_block(uint8_t *block, size_t len);

  RtlAdapter _device;
  const devourer::DeviceConfig _cfg;
  Logger_t _logger;
  jaguar3::ChipVariant _variant;
  int _xtal_cap = -1; /* current crystal-cap code (SetXtalCap) */
  jaguar3::HalJaguar3 _hal;
  /* Lazy LA-mode capture helper (la_capture). */
  std::unique_ptr<devourer::LaCapture> _la;
  jaguar3::RadioManagementJaguar3 _radioManagement;
  /* phydm dynamic mechanisms (FA/DIG/CCK-PD/EDCCA), ticked from the coex
   * thread every ~2 s like the vendor watchdog. */
  jaguar3::PhydmRuntimeJaguar3 _phydm;
  /* Wide-TX IGI floor policy (DeviceConfig::Tuning::wide_tx_igi_floor, both
   * dies). _wide_tx_seen records that this session has transmitted a
   * >= 40 MHz frame (build_tx_block, set once); it is cleared by Init,
   * InitWrite and Stop, and nothing else. While it is set the floor follows
   * the TUNED width: on at 40/80 MHz, off (IGI clamped back into the normal
   * window) at any narrower width. A session that only receives at 40 MHz,
   * or only transmits 20 MHz frames into a 40 MHz channel as a ground
   * station does, never sets it and keeps its full RX sensitivity. Caller
   * holds _reg_mu (or is pre-coex bring-up). */
  void apply_igi_floor_locked(uint8_t channel, ChannelWidth_t width,
                              bool wide_tx_seen);
  void apply_igi_floor_locked(uint8_t channel, ChannelWidth_t width) {
    apply_igi_floor_locked(channel, width,
                           _wide_tx_seen.load(std::memory_order_relaxed));
  }
  std::atomic<bool> _wide_tx_seen{false};
  /* The live floor: starts at _cfg.tuning.wide_tx_igi_floor, moved by
   * SetWideTxIgiFloor under _reg_mu. Read only by apply_igi_floor_locked,
   * under _reg_mu (or in pre-coex bring-up). */
  std::atomic<uint8_t> _wide_tx_igi_floor{_cfg.tuning.wide_tx_igi_floor};
  SelectedChannel _channel{};
  /* Mirrors _channel.ChannelWidth as a devourer bw code (0/1/2 = 20/40/80 MHz)
   * so the RX completion handler can read the currently-tuned width without
   * taking _reg_mu — same relaxed-atomic-mirror pattern as _txpkt_img below.
   * parse_phy_sts_jgr3 needs it on every frame to resolve rxsc 0 ("full
   * configured bandwidth", phydm_rxsc_2_bw) to an actual width. Written
   * wherever _channel.ChannelWidth is set (Init, InitWrite, SetMonitorChannel,
   * FastSetBandwidth); FastRetune never changes width. */
  std::atomic<uint8_t> _rx_bw_code{0};
  Action_ParsedRadioPacket _packetProcessor = nullptr;
  /* Runtime TX-power knobs (atomic so GetTxPowerState's cached snapshot is
   * readable cross-thread). Flat override -1 = the chip's efuse-calibrated
   * power; offset in 0.25 dB reference steps. Applied live under _reg_mu once
   * brought up; recorded and folded at InitWrite before. */
  std::atomic<int> _tx_pwr_override{-1};
  std::atomic<int> _tx_pwr_offset_steps{0};
  /* Rotating SW_DEFINE tag stamped when tx.report is on — the CCX report
   * echoes its low byte, correlating reports to frames (src/TxReport.h).
   * 64-bit: the counter also gates the sampled SPE_RPT request (every Nth
   * frame), and a narrow counter's wrap would jump the sampling phase for
   * any N that doesn't divide it — off-modulo tag deltas masquerading as
   * dropped reports at every seam. */
  std::atomic<uint64_t> _tx_rpt_tag{0};
  /* Per-packet TX-power banks (SetTxPacketPowerOffsetQdb / radiotap
   * DBM_TX_POWER). _txpkt_banks is the allocation policy,
   * mutated under _reg_mu; _txpkt_img mirrors its committed 0x1e70[31:16]
   * image so the TX hot path resolves an already-programmed offset to its
   * bank type from ONE relaxed atomic load (a miss takes _reg_mu and
   * reprograms). _txpkt_dflt_* is the session default stamped on frames
   * without a radiotap DBM_TX_POWER field. */
  jaguar3::TxPktPwrBankPlanner _txpkt_banks;
  std::atomic<uint16_t> _txpkt_img{0};
  std::atomic<int> _txpkt_dflt_idx{0};
  std::atomic<uint8_t> _txpkt_dflt_type{0};
  bool _txpkt_ram_cleared = false; /* one-time macid-1 BB-RAM clear done */
  /* Resolve a power-index offset to a descriptor type: lock-free on a bank
   * hit / zero; takes _reg_mu and programs 0x1e70 on a miss. */
  uint8_t txpkt_type_for_idx(int idx);
  /* Program 0x1e70[31:16] from the planner image + the one-time defensive
   * macid-1 RAM clear. Caller holds _reg_mu (or pre-coex bring-up). */
  void apply_txpkt_banks_locked();
  /* Requested-dB -> bank power-index steps (cfg.tuning.txpkt_step_qdb). */
  int txpkt_idx_for_qdb(int qdb) const;
  /* A-MPDU TX mode (SetAmpduMode). Guarded by its own _ampdu_mu, taken only
   * to copy a snapshot (send_packet / send_packets / GetAmpduMode) or to
   * assign (SetAmpduMode) - never _reg_mu, which SetAmpduMode's register
   * programming holds for a USB write the send path must not wait behind.
   * Not std::atomic<AmpduMode>: 7 bytes, not lock-free, and it would pull in
   * libatomic on GCC. */
  devourer::AmpduMode _ampdu;
  mutable std::mutex _ampdu_mu;
  devourer::AmpduMode ampdu_snapshot() const {
    std::lock_guard<std::mutex> lk(_ampdu_mu);
    return _ampdu;
  }
  /* Rail-hit flags from the last apply (references clamped at 0/0x7f). */
  std::atomic<bool> _txpwr_sat_low{false};
  std::atomic<bool> _txpwr_sat_high{false};
  /* Bring-up completion: gates the live apply (+ _reg_mu use) in the setters. */
  bool _brought_up = false;
  /* Busy-NHM recipe cache (ArmNhmBusy): the composed 0x1e40/0x1e60 dwords
   * once the recipe is programmed. Cleared by anything else that programs
   * the CCX engine (GetRxEnergy with_nhm, a CLM arm via with_ccx), by a full
   * channel set, FastSetBandwidth, Stop and Init/InitWrite.
   * The four fields below are guarded by busy_window_mutex(). */
  bool _nhm_busy_ready = false;
  uint32_t _nhm_busy_1e40 = 0, _nhm_busy_1e60 = 0;
  /* A window armed by ArmNhmBusy whose result still describes the current
   * channel: ReadNhmBusy answers only while it is set. A hop clears it but
   * keeps the recipe (the hop does not touch 0x1e40/0x1e60). */
  bool _nhm_busy_armed = false;
  void nhm_busy_forget() {
    _nhm_busy_ready = false;
    _nhm_busy_armed = false;
  }
  /* Rolling per-frame RX link-quality aggregate (GetRxQuality). */
  devourer::RxQualityAccumulator _rxq;
  devourer::RxPathActivityAccumulator _rxpaths;
  devourer::CfoTracker _cfo; /* closed-loop CFO tracker (DEVOURER_CFO_TRACK) */
  /* Frame counter for periodic NDPA sounding (DEVOURER_TX_NDPA=N). */
  uint64_t _ndpa_ctr = 0;
  /* TX beamforming apply state (DEVOURER_BF_TXBF). The entry is configured at
   * InitWrite (arm_beamformer_entry); the apply toggle is enabled from the RX
   * loop only after a Compressed Beamforming Report from _bf_peer is ingested
   * (blind apply degrades). */
  bool _bf_txbf_armed = false;
  std::atomic<bool> _bf_apply_on{false};
  std::atomic<uint64_t> _bf_cbr_count{0};
  uint8_t _bf_peer[6] = {0};
  /* dis_cca sticky state, one field per gate — re-applied after
   * SetMonitorChannel (the channel set rewrites the BB CCA registers) and
   * handed to phydm as edcca_track. Both false is the default. Caller holds
   * _reg_mu. There is deliberately no combined flag: every consumer wants
   * one specific gate, and the single all-or-nothing bool this replaced was
   * how EDCCA tracking ended up keyed on the wrong one. */
  bool _cca_primary_disabled = false;
  bool _cca_edcca_disabled = false;
  void apply_cca_mode_locked(bool disabled);
  void apply_cca_gates_locked(bool primary_disabled, bool edcca_disabled);
  /* TX+RX intent (DEVOURER_TX_WITH_RX at InitWrite / an RX-side Init):
   * keeps the RX filters open across the TX bring-up. */
  bool _rx_wanted = false;
  /* Cached 8822E per-channel-group efuse base refs (the values InitWrite
   * derived, incl. the 0x4b fallback) so an offset-only step recomputes
   * effective refs without re-deriving; invalidated by a channel change. */
  uint8_t _pwr_ref_a = 0, _pwr_ref_b = 0;
  bool _pwr_ref_valid = false;
  /* True while the 0x3a00 per-rate diff table is zeroed (flat semantics /
   * 8822C default shape) — repeated flat steps then skip the 32-dword
   * re-zero. */
  bool _diffs_zeroed = false;
  /* Caller-supplied per-rate TXAGC diffs (SetTxPowerRateDiffs), in place of
   * the die's default shape (the 8822E's phy_reg_pg table, the 8822C's flat
   * reference). std::nullopt = that default. Read/written under _reg_mu once
   * brought up. */
  std::optional<devourer::TxRateDiffsQdb> _rate_diffs;
  /* Re-program TXAGC from the current knob state. full=true re-derives the
   * 8822E efuse refs + rewrites the per-rate diff table (bring-up / channel
   * change / flat<->efuse transitions); full=false is the light offset step.
   * Caller holds _reg_mu when the coex thread may be running. */
  void apply_tx_power_current(bool full);
  /* Golden-init replay (DEVOURER_REPLAY_WSEQ, debug.replay_wseq): apply a
   * captured kernel register-write stream verbatim at the end of InitWrite —
   * the hardware-diff lever (same as Jaguar2's; found the 8822B RF18 bug). */
  void apply_replay_wseq();
  bool ac_queue_ok() const;
  void apply_ac_tx_queue_knobs();
  /* 8822E eFEM (rfe 21-24) GPIO pin-function routing — kernel-parity port of
   * _efem_pinmux_config/pinmux_set_func_8822e for RFE_CTRL_3/5/7/8/9/11.
   * Routes the DPDT antenna transfer switch to the RFE engine (hardware
   * TX/RX switching) instead of the b5a6df7 static write that deafened RX
   * path B. Applied by apply_dpdt_route_8822e(). */
  void efem_pinmux_8822e();
  /* 8822E DPDT antenna-transfer-switch routing — mode dispatch
   * (_cfg.tuning.dpdt_8822e: efem/legacy/bit24/skip) + the PAD_CTRL1[29:28]
   * post-coex re-assert. No-op on non-8822E. MUST run after
   * coex_wlan_only_init (coex GPIO_MUXCFG writes would mask the RFE routing).
   * Called from BOTH Init (RX bring-up) and InitWrite (TX bring-up) so RX-only
   * sessions get chain B too — the kernel routes it in rtl8822e_init_misc,
   * which runs in both directions. */
  void apply_dpdt_route_8822e();
  /* Runtime TX-mode default (SetTxMode/ClearTxMode). */
  std::optional<devourer::TxMode> _tx_mode_default;

  /* CW single-tone (StartCwTone/StopCwTone) saved state: the pre-tone RF 0x00
   * (path A, full 20-bit). CCA/PMAC restore to fixed values, so no BB snapshot
   * is needed. _cw_active guards double start/stop. */
  bool _cw_active = false;
  uint32_t _cw_rf00 = 0;
  /* Modulated continuous TX (StartContinuousTx/StopContinuousTx) guard + saved
   * TRX state for a clean restore (TX-queue pause byte 0x522, CCK-TX path
   * 0x1a04[31:28]), captured by the phydm_stop_ic_trx-equivalent at start. */
  bool _cont_active = false;
  uint8_t _cont_txpause = 0;
  uint32_t _cont_ccktx = 0;
  /* Coex runtime: a background thread that drains bulk-IN, dispatches firmware
   * C2H reports (BT-info etc.) and runs the periodic coex decision so the FW's
   * PTA keeps the antenna with WLAN during sustained TX.
   * THREADING CONTRACT: while a TX session is active (between InitWrite and Stop)
   * the ~2 s housekeeping tick, StartRxLoop's one-shot RX-filter restore, and
   * every channel retune (SetMonitorChannel / FastRetune — register RMW)
   * serialize on _reg_mu. The TX hot path (send_packet) does no register I/O of
   * its own, so it runs lock-free alongside them; a radiotap-CHANNEL hop inside
   * send_packet takes the lock only for the retune itself (so a hop can be
   * delayed by up to one coex tick). Callers must still not invoke SetTxPower
   * mid-session. Bulk-IN has exactly one reader at a time: while StartRxLoop is
   * active (_rx_loop_active) the coex thread skips its C2H drain — the RX async
   * loop sees the C2H reports as part of its stream. */
  std::thread _coex_thread;
  std::atomic<bool> _coex_stop{false}; /* written by Stop/~/re-init, read by the coex loop */
  void coex_runtime_loop();
  /* Nominal beacon interval in TU while a beacon is active (0 = none); the
   * AdjustBeaconTiming one-shot tweak restores to this. */
  int _bcn_interval_tu = 0;
  /* StartBeacon reached its first enabling write (under _reg_mu). Set before
   * that write, cleared by StopBeacon or a successful rollback, so a beacon
   * that failed mid-arm is still disarmable. */
  bool _bcn_hw_touched = false;
  bool disable_beacon_locked(); /* the StopBeacon writes; caller holds _reg_mu */
  void rollback_beacon_arm_locked(const char *why); /* see the definition */
  /* TBTT-grid offset vs the TSF, in µs: TBTT fires at TSF % period == this.
   * 0 after StartBeacon and after every fine steer (the EN_BCN_FUNCTION
   * re-latch re-derives the grid from the TSF); each coarse interval-tweak
   * steer moves the grid by its applied shift without moving the TSF, so the
   * coarse path's TBTT phase-alignment must subtract it. Guarded by _reg_mu. */
  int64_t _tbtt_off_us = 0;
  /* StartRxLoop stop request (StopRxLoop). */
  volatile bool _rx_stop = false;

  void start_rx_loop(Action_ParsedRadioPacket packetProcessor, bool clear_stale);

  /* True while StartRxLoop owns bulk-IN (gates the coex thread's drain). */
  std::atomic<bool> _rx_loop_active{false};
  /* Set when InitWrite zeroes the RX filters (0x6A0-0x6A4) for TX-only
   * throughput; StartRxLoop restores the monitor_rx_cfg values and clears it. */
  bool _rx_filters_closed = false;
  /* Serializes the coex housekeeping tick against StartRxLoop's register
   * restore (the only two register writers during an active TX session). */
  std::mutex _reg_mu;
  devourer::StationArm _station; /* under _reg_mu */
  /* The station arm's readiness gate, committed late: false from the top of
   * Init/InitWrite until that bring-up has made its last port-0 write (the
   * BF beamformee identity into MACID, the configured ACK responder), and
   * left false by a bring-up that throws. Not _brought_up: that flag goes
   * true mid-bring-up because the tail's own setters apply live only once it
   * is set. Under the station lock. */
  bool _station_ready = false;
};

#endif /* RTL_JAGUAR3_DEVICE_H */
