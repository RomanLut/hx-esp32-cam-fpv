#include "RxFilter.h"
#include "RtlJaguar2Device.h"
#include "PktBufWindow.h"
#include "AcTxQueue.h"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <span>
#include <thread>
#include <stdexcept>
#include <utility>
#include <vector>

#include "AckResponder.h"
#include "RadiotapPeek.h"
#include "RadiotapTxFlags.h" /* HT MCS field decoder (LDPC/STBC) */
#include "TxAggPlan.h"
#include "RxParseAbort.h" /* rx.parse_abort — abandoned-aggregate event */
#include "TxReport.h"

#include "BeamformingSounder.h"
#include "ChannelFreq.h" /* radiotap CHANNEL freq -> channel (per-packet hop) */
#include "FrameParserJaguar2.h"
#include "Jaguar2Calibration.h"
#include "NhmReader.h"
#include "ToneMask.h"
#include "RateDefinitions.h"
#include "RtlTsf.h" /* REG_TSFTR read/write shared with Jaguar1/3 */
#include "RxPacket.h"
#include "SignalStop.h" /* g_devourer_should_stop */
extern "C" {
#include "ieee80211_radiotap.h" /* MRateToHwRate + radiotap iterator */
}

RtlJaguar2Device::RtlJaguar2Device(RtlAdapter device, Logger_t logger,
                                   jaguar2::ChipVariant variant,
                                   devourer::DeviceConfig cfg)
    : _device{device}, _cfg{std::move(cfg)}, _logger{logger},
      _variant{variant}, _hal{device, logger, variant, _cfg},
      _macinit{device, logger, variant}, _fw{device, logger, variant} {}

RtlJaguar2Device::~RtlJaguar2Device() {
  /* Inert on this generation (its send path is synchronous), but the invariant
   * belongs to every device: nothing gets released while a transfer the
   * transport still owns is outstanding. */
  _device.quiesce_tx();
  /* Safety net: restore the chip if a CW tone is still armed. */
  StopCwTone();
  stop_pwrtrack();
  stop_dig();
  pcie_quiesce();
  /* Safety net: a station arm the caller did not clear ends with the
   * device, not with whatever state the chip is left in. */
  try {
    std::lock_guard<std::mutex> lk(_reg_mu);
    if (_station.armed())
      (void)_station.clear(_device, _logger, "Jaguar2");
  } catch (...) {
  }
}

void RtlJaguar2Device::bring_up(SelectedChannel channel) {
  /* Cold bring-up shared by Init (RX) and InitWrite (TX). Order mirrors the
   * HalMAC _halmac_init_hal / vendor rtl88x2bu flow: pre-init -> power-on ->
   * chip-version -> init_system_cfg -> firmware DLFW -> post-DLFW MAC cfg +
   * USB RX-DMA + BB/RF enable -> BB/AGC/RF phydm tables -> TRX mode -> channel
   * -> LCK -> IQK -> coex WL grant -> enable RX/TX MAC engine. */
  /* 5/10 MHz narrowband: bring the chip up at 20 MHz and re-clock at the END
   * (kernel-flow parity — the vendor NB switch only ever runs as a retune on
   * an initialized interface via iw / the OpenHD monitor_chan_override; with
   * the NB re-clock applied mid-bring-up, IQK and the TRX re-assert run
   * against the divided BB clock and the chip comes up deaf both directions —
   * hardware-bisected on the T3U with a known-good Jaguar3 NB peer). */
  const uint8_t bw_final = static_cast<uint8_t>(channel.ChannelWidth);
  const bool nb = (bw_final == 5 || bw_final == 6);
  _hal.coex_forget();
  const uint8_t bw = nb ? 0 : bw_final;
  /* DLFW download BEFORE trx/queue config (HalMAC order): running init_trx first
   * over-allocates the FIFOPAGE queues and wedges the DLFW bcn-valid.
   *
   * Retry the FULL power-on + DLFW as a unit. On a warm/idle chip the FW-boot
   * handshake (0x80=0xC078) intermittently hangs, and re-resetting only the CPU
   * (download_firmware's own retry) is often not enough — the combo chip needs a
   * fresh power cycle. The vendor recovers the same way: _halmac_init_hal's
   * power_on re-toggles OFF/ON on a "warm reboot" (PWR_UNCHANGE) and the driver
   * layer retries init on failure. Each attempt here re-runs the complete
   * pre-init -> power-on -> system-cfg -> DLFW, giving the chip a clean slate. */
  bool fw_ok = false;
  constexpr int kBringupTries = 4;
  /* rtw88 applies the PCIe interface-PHY MDIO config once at probe, before
   * the first power-on of the session. SYS_CFG1 (the cut) is readable on
   * the unpowered MAC over MMIO, so the cut-gated 8822B tables and the
   * cut-independent 8821C write both run here, ahead of power_on(). A timed-
   * out MDIO row is retried once as a whole table; rtw88 only warns on it. */
  _pcie_quiesced = false; /* a new session re-arms the chip; teardown must run again */
  if (!_device.is_usb()) {
    _hal.read_chip_version();
    if (!_macinit.pcie_phy_cfg(_hal.chip_version().cut) &&
        !_macinit.pcie_phy_cfg(_hal.chip_version().cut))
      _logger->warn("RtlJaguar2Device: PCIe interface-PHY MDIO table incomplete "
                    "after retry — continuing (rtw88 warns here too)");
  }
  for (int attempt = 0; attempt < kBringupTries && !fw_ok; attempt++) {
    if (attempt > 0)
      _logger->error("RtlJaguar2Device: DLFW failed — full power-cycle retry "
                     "{}/{}",
                     attempt + 1, kBringupTries);
    /* rtw88 order: rtw_hci_setup precedes rtw_mac_power_on — on PCIe this
     * programs the TRX buffer-descriptor ring registers (the DLFW rsvd-page
     * path needs the BCN ring live), and it re-runs per attempt because the
     * power seq touches 0x300. No-op on USB. */
    _device.hci_setup();
    _macinit.pre_init_system_cfg();
    _hal.power_on();
    _hal.read_chip_version();
    _macinit.init_system_cfg(channel.ChannelWidth, _hal.chip_version().cut);
    fw_ok = _fw.download_default_firmware();
  }
  if (!fw_ok)
    throw std::runtime_error("RtlJaguar2Device: firmware DLFW failed");
  _logger->info("RtlJaguar2Device: firmware booted (bw={})", (int)bw);

  if (!_macinit.init_mac_cfg(channel.ChannelWidth))
    throw std::runtime_error("RtlJaguar2Device: init_mac_cfg failed");
  /* Propagate the queue-init reserved-page boundary to the FW downloader (0 during
   * the pre-queue-init FW stage) so a beacon rsvd-page download targets the real
   * boundary, not page 0 — the page-0 bug fixed on J3. */
  _fw.set_rsvd_boundary(_macinit.rsvd_boundary());
  if (_device.is_usb())
    _macinit.init_usb_cfg(); /* PCIe RX = the BD ring, no RX-DMA agg cfg */
  _macinit.enable_bb_rf(true);
  _logger->info("RtlJaguar2Device: MAC cfg + BB/RF enabled");

  uint8_t rfe = _hal.read_efuse_rfe();
  /* The kernel uses rfe_type=3 for the T3U even with an unprogrammed efuse
   * (devourer reads 0xff -> defaults 0). rfe_type selects the BB/RF phydm
   * conditional blocks AND the RFE antenna-switch pins; the wrong variant leaves
   * the TX front-end mis-routed. DEVOURER_RFE=N overrides. */
  if (_cfg.tuning.rfe_type)
    rfe = *_cfg.tuning.rfe_type;
  _rfe = rfe; /* cache for SetMonitorChannel retune */

  /* Arm the FW dynamic engine: halmac send_general_info (GENERAL_INFO +
   * PHYDM_INFO H2C pair) — the only H2C traffic the kernel driver produces
   * (usbmon-verified), sent right after DLFW. Without it the 8822B FW never
   * runs its bandwidth-keyed RXBB assist and narrowband RX/TX is dead.
   * package_type is FW-reported via the mac-hidden C2H in the kernel flow
   * (7 on the bench 8822BU); devourer doesn't parse that C2H yet — 7 for the
   * 8822B, 0 (unknown) for the 8821C. */
  {
    const bool r2t2r = _hal.chip_version().rf_2t2r != 0;
    const uint8_t pkg = _variant == jaguar2::ChipVariant::C8822B ? 7 : 0;
    _macinit.send_fw_general_info(rfe, r2t2r, _hal.chip_version().cut, pkg);
  }

  /* Optional firmware register IO-offload of the static BB/AGC/RF phy tables
   * (DEVOURER_FW_TABLE_OFLD): batch the write stream through HalMAC cfg_param so
   * the fw replays it on-chip — collapses the ~5700–9200 per-init USB register
   * transfers into a handful of bulk transfers. Falls back to a direct re-apply
   * (idempotent) if the transport errors. */
  const int ofld = _cfg.tuning.fw_table_offload;
  if (ofld && _device.is_usb()) {
    devourer::HalmacCfgParam::Transport tp;
    tp.dl_rsvd_page = [this](uint16_t pg, const uint8_t *b, uint32_t l) {
      return _fw.download_rsvd_page(pg, b, l, /*beacon_desc=*/false);
    };
    tp.send_h2c_pkt = [this](const uint8_t pkt[32]) {
      return _macinit.h2c_pkt(pkt);
    };
    tp.next_seq = [this]() { return _macinit.next_h2c_seq(); };
    tp.settle = [this]() { _macinit.wait_h2c_drained(); };
    tp.verify_read = [this](uint16_t a) { return _device.rtw_read32(a); };
    tp.cfg_pg_addr = _macinit.cfg_param_page();
    tp.cfg_loc = _macinit.cfg_param_loc();
    devourer::HalmacCfgParam cfg(tp, _logger);
    _hal.apply_bb_rf_agc_tables(rfe, &cfg, /*offload_rf=*/(ofld & 2) != 0);
    if (!cfg.ok()) {
      _logger->warn("RtlJaguar2Device: fw table offload failed — re-applying "
                    "tables direct");
      _hal.apply_bb_rf_agc_tables(rfe);
    } else {
      _logger->info("RtlJaguar2Device: PHY tables applied via fw offload "
                    "({} commands)",
                    cfg.total());
    }
  } else {
    _hal.apply_bb_rf_agc_tables(rfe);
    _logger->info("RtlJaguar2Device: PHY tables applied");
  }

  /* halrf kfree init: read the PPG efuse trims and apply the PA-bias RF LUT
   * correction (write-only LUT state — the 0x3f sequence visible in the
   * kernel's golden init). Vendor order: right after the table apply and
   * BEFORE config_trx_mode — the mode-table window writes there (RF 0xef
   * toggles) alias the RF 0x51/0x52 reads the PA-bias word is recomposed
   * from. */
  _hal.kfree_init();
  _hal.config_trx_mode(); /* RF mode table + TX/RX antenna-path HW blocks */
  _hal.set_channel_bw(static_cast<uint8_t>(channel.Channel), bw, rfe,
                      channel.ChannelOffset);
  _hal.do_lck(); /* LC calibration — lock the RF LO */

  /* IQK runs by default on both variants (DEVOURER_SKIP_IQK to skip). The 8821C
   * halrf_iqk_8821c port reports a clean pass and — with the AFE quad
   * (0xc58/0xc5c/0xc60/0xc6c) added to its backup/restore so afe_setting(false)'s
   * IQK-exit values don't persist — no longer disturbs the OFDM/HT TX path. */
  /* Persistent calibration (IQK + thermal tracking) — construct once here now
   * that cut / rf-type are known, so the thermal tick can reuse it post-bring-up. */
  _cal = jaguar2::make_jaguar2_calibration(
      _variant, _device, _logger, _hal.chip_version().cut,
      _hal.chip_version().rf_2t2r != 0);
  if (!_cfg.tuning.skip_iqk) {
    _cal->iqk_trigger(channel.Channel <= 14);
  } else {
    _logger->info("Jaguar2: IQK SKIPPED (tuning.skip_iqk)");
  }
  /* Re-assert the TX/RX antenna-path routing AFTER IQK. In the vendor flow
   * config_phydm_trx_mode runs from the post-calibration channel-set (PHY_SwChnl),
   * i.e. AFTER IQK — devourer ran it before IQK, and IQK's TX-path loopback +
   * one-shot apply-bit toggling (0xc94/0x80c/0x93c) leave the TX antenna path
   * disturbed with nothing to restore it (RX is unaffected, which is why RX
   * worked but TX radiated no valid frame). Gated for A/B bisection. */
  if (!_cfg.tuning.skip_trx_reassert) {
    _hal.config_trx_mode();
    _logger->info("Jaguar2: TX/RX path re-asserted post-IQK");
  }
  /* phydm DM-init RFE mux + TXBF init — the kernel runs these from
   * odm_dm_init (phydm_rfe_init) and rtl8822b_phy_bf_init after calibration.
   * devourer previously skipped both, leaving 0x1990=0 (RFE source mux) and
   * 0x1c94=0x5fff5fff (BB-table default, not the bf_init 0xafffafff).
   * 8821C: phydm_rfe_8821c is #if 0 in the vendor (no RFE-mux writes) so
   * rfe_init is skipped; the 8821C antenna is routed by switch_rf_set +
   * coex_wlan_only_8821c. bf_init IS run (rtl8821c_phy_bf_init) but via the
   * 8821C-specific MU/TXBF setup, not the 8822B 0x1c94-only write. */
  if (!_cfg.tuning.skip_rfe_init) {
    if (_variant == jaguar2::ChipVariant::C8821C) {
      _hal.bf_init_8821c();
    } else {
      _hal.rfe_init();
      _hal.bf_init();
    }
  }
  /* Program per-rate TXAGC from the EFUSE power-by-rate calibration (the level
   * the kernel uses), through the runtime-knob composer so a flat override /
   * offset recorded before bring-up folds in here. DEVOURER_TX_PWR (flat
   * override) applied later in InitWrite still wins for debug.
   * DEVOURER_SKIP_TXPWR keeps the BB-table default. */
  if (!_cfg.tuning.skip_txpwr)
    apply_tx_power_current();
  /* Grant the antenna to WLAN (combo chip) — must precede enable. */
  if (!_cfg.tuning.skip_coex)
    _hal.coex_wlan_only(channel.Channel > 14);
  else
    _logger->info("Jaguar2: coex WL grant SKIPPED (tuning.skip_coex)");
  _hal.enable_rx(); /* CR MACTX|MACRX + RCR + IGI — enables both TX and RX */
  if (nb) {
    /* The end-of-bring-up narrowband re-clock (see the top of this function).
     * A pure re-tune: RF18 comes out identical to the 20 MHz set (NB keeps
     * the 20 MHz RF encoding), only the 0x8ac/0x8c4/0x8c8 clock state and the
     * BB reset differ. */
    _hal.set_channel_bw(static_cast<uint8_t>(channel.Channel), bw_final, _rfe,
                        channel.ChannelOffset);
  }
  _brought_up = true;

  /* DEVOURER_DIS_CCA — disable the MAC carrier-sense gate at bring-up (as
   * Jaguar3 does) so injected/beacon TX punches through a busy channel instead
   * of deferring. Runtime equivalent: SetCcaMode. */
  if (_cfg.tuning.disable_cca)
    SetCcaMode(true);

  /* ACK window (DEVOURER_ACK_TIMEOUT_US): one library default on every
   * generation — see the DeviceConfig field doc. */
  _device.rtw_write8(0x0640, static_cast<uint8_t>(
      _cfg.tx.ack_timeout_us > 255   ? 255
      : _cfg.tx.ack_timeout_us < 1 ? 1
                                     : _cfg.tx.ack_timeout_us));
  apply_ac_tx_queue_knobs();

  /* DEVOURER_XTAL_CAP — apply the crystal-cap trim once the AFE is up
   * (issue #217, the narrowband CFO lever). */
  if (_cfg.tuning.xtal_cap)
    SetXtalCap(*_cfg.tuning.xtal_cap);

  /* Thermal TX-power tracking: prime the calibration with the
   * efuse baseline + channel and start the ~2 s tick. Covers both Init (RX)
   * and InitWrite (TX-only). Disabled by knob or an unprogrammed efuse
   * baseline (0xFF), where a delta would be meaningless. */
  if (_cfg.tuning.thermal_track && _cal) {
    uint8_t raw = 0, baseline = 0xff;
    _hal.read_thermal(raw, baseline);
    if (baseline != 0xff) {
      _cal->set_pwr_track_ctx(baseline, static_cast<uint8_t>(channel.Channel));
      start_pwrtrack();
    } else {
      _logger->info("Jaguar2: thermal tracking disabled (unprogrammed efuse "
                    "baseline 0xBA=0xFF)");
    }
  }
}

void RtlJaguar2Device::start_pwrtrack() {
  _pwrtrack_stop = false;
  _pwrtrack_thread = std::thread([this] {
    /* ~2 s cadence via steady_clock, polled in short slices so the dtor join
     * returns promptly on shutdown. */
    auto next = std::chrono::steady_clock::now();
    uint64_t skipped = 0;
    while (!_pwrtrack_stop && !g_devourer_should_stop) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      if (std::chrono::steady_clock::now() < next)
        continue;
      next += std::chrono::seconds(2);
      std::lock_guard<std::mutex> lk(_reg_mu);
      /* Don't perturb a bare CW/continuous carrier — the tick's 0xc94/0xc1c
       * writes would corrupt the tone and its saved-state restore. */
      if (_cw_active || _cont_active)
        continue;
      int cck = -1, ofdm = -1, mcs7 = -1;
      _hal.txagc_shadow(cck, ofdm, mcs7);
      /* Same hazard as the DIG thread: a register read that throws under RX
       * load must skip this tick, not terminate the process. Counted and
       * rate-limited the same way. */
      try {
        _cal->pwr_track(ofdm);
      } catch (const std::exception &e) {
        if (skipped++ % 100 == 0)
          _logger->warn("Jaguar2 thermal track: tick skipped after a failed "
                        "register access ({}), {} so far", e.what(), skipped);
      }
    }
  });
  _logger->info("RtlJaguar2Device: thermal-track thread started");
}

void RtlJaguar2Device::stop_pwrtrack() {
  _pwrtrack_stop = true;
  if (_pwrtrack_thread.joinable())
    _pwrtrack_thread.join();
}

void RtlJaguar2Device::apply_tx_power_current() {
  const int off = _tx_pwr_offset_steps;
  const int flat = _tx_pwr_override;
  if (flat >= 0) {
    /* Flat override + offset, composed BEFORE set_tx_power_flat (whose &0x3f
     * would wrap an over-range compose instead of clamping). */
    int idx = flat + off;
    bool lo = false, hi = false;
    if (idx < 0) { idx = 0; lo = true; }
    if (idx > 63) { idx = 63; hi = true; }
    _hal.set_txpwr_saturation(lo, hi);
    _hal.set_tx_power_flat(static_cast<uint8_t>(idx));
    return;
  }
  _hal.apply_tx_power(static_cast<uint8_t>(_channel.Channel),
                      static_cast<uint8_t>(_channel.ChannelWidth), _rfe, off,
                      _rate_diffs ? &*_rate_diffs : nullptr);
}

void RtlJaguar2Device::apply_replay_wseq() {
  /* Golden-init replay (DEVOURER_REPLAY_WSEQ): apply a captured register
   * write sequence verbatim (e.g. the kernel driver's post-DLFW init from a
   * usbmon capture), OVERRIDING everything devourer configured — the debug
   * lever for hardware-diffing devourer against the vendor's end state, and
   * for sweeping individual MAC registers post-bring-up (e.g. the A-MPDU
   * pacing regs, tests/ampdu_pacing_sweep.sh). Runs at the end of BOTH Init
   * and InitWrite, so RX and TX bring-ups can be poked alike. */
  if (_cfg.debug.replay_wseq.empty())
    return;
  FILE *fp = fopen(_cfg.debug.replay_wseq.c_str(), "r");
  if (!fp) {
    _logger->error("replay_wseq: cannot open {}", _cfg.debug.replay_wseq);
    return;
  }
  unsigned addr, width;
  unsigned long long val;
  size_t n = 0;
  while (fscanf(fp, "%x %u %llx", &addr, &width, &val) == 3) {
    if (width == 1)
      _device.rtw_write8(static_cast<uint16_t>(addr),
                         static_cast<uint8_t>(val));
    else if (width == 2)
      _device.rtw_write16(static_cast<uint16_t>(addr),
                          static_cast<uint16_t>(val));
    else
      _device.rtw_write32(static_cast<uint16_t>(addr),
                          static_cast<uint32_t>(val));
    if (++n % 1000 == 0)
      _logger->info("replay_wseq: {} writes applied", n);
  }
  fclose(fp);
  _logger->info("replay_wseq: DONE — {} writes from {}", n,
                _cfg.debug.replay_wseq);
}

bool RtlJaguar2Device::SetAckResponder(const devourer::MacAddr &mac) {
  if (!devourer::ack::is_unicast(mac.data())) {
    /* A station cannot ACK-target a group address, so this arm could never
     * fire. Refusing beats returning true for a responder that will read as
     * silently dead — the shape AdapterCaps.h records from the 8821AU
     * episode. Only the precondition is enforced here: adopting the shared
     * readback verify() too wants a bench cell per die, since a family whose
     * 0x0102 does not read back would start refusing healthy arms. */
    _logger->error("{}: ACK responder needs a UNICAST MAC (I/G set in "
                   "{:02x}) — not armed",
                   "Jaguar2", mac.bytes[0]);
    return false;
  }
  /* Under _reg_mu end to end: the station check and the port write must be
   * one step, or a SetStationIdentity between them has its identity
   * overwritten while it still reads as armed. No caller (the Init/InitWrite
   * config arms included) holds _reg_mu here. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_station.armed()) {
    _logger->error("Jaguar2: ACK responder refused: a station identity owns "
                   "port 0 (ClearStationIdentity first)");
    return false;
  }
  /* Hardware ACK responder (src/AckResponder.h): port identity + net_type so
   * the MAC auto-ACKs unicast frames to `mac`. Same registers the proven
   * StartBeacon/AP path programs, minus the beacon machinery. */
  if (!devourer::ack::enable(_device, mac.data())) {
    if (!devourer::ack::disable_verified(_device)) {
      _logger->error("Jaguar2: ACK responder arm failed and rollback did "
                     "not latch; hardware state is unknown");
    } else {
      _logger->error("Jaguar2: ACK responder arm register write failed");
    }
    return false;
  }
  _logger->info("Jaguar2: hardware ACK responder armed for "
                "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
                mac.bytes[0], mac.bytes[1], mac.bytes[2], mac.bytes[3],
                mac.bytes[4], mac.bytes[5]);
  return true;
}

bool RtlJaguar2Device::SetStationIdentity(const devourer::MacAddr &own,
                                          const devourer::MacAddr &bssid) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (!_station_ready) {
    _logger->error("Jaguar2: station identity refused until bring-up "
                   "(Init/InitWrite) has finished");
    return false;
  }
  /* The beacon's own record, not net_type: a ClearAckResponder can close the
   * gate under a live beacon, and net_type alone would then read "free". */
  if (!_bcn_mpdu.empty()) {
    _logger->error("Jaguar2: station identity refused: the beacon owns port "
                   "0 (StopBeacon first)");
    return false;
  }
  /* A StartBeacon whose rollback did not land leaves the beacon enables set
   * with no beacon recorded; the StopBeacon that retires them writes
   * net_type. */
  if (_bcn_hw_touched) {
    _logger->error("Jaguar2: station identity refused: a beacon's hardware "
                   "state is still set (StopBeacon first)");
    return false;
  }
  return _station.arm(_device, own, bssid, _cfg.tx.retry_limit, _logger,
                      "Jaguar2");
}

bool RtlJaguar2Device::ClearStationIdentity() {
  std::lock_guard<std::mutex> lk(_reg_mu);
  return _station.clear(_device, _logger, "Jaguar2");
}

void RtlJaguar2Device::ClearAckResponder() {
  std::lock_guard<std::mutex> lk(_reg_mu);
  /* The gate this closes is the station's too: a clear here would leave the
   * station deaf to its AP while it still reads as armed. */
  if (_station.armed()) {
    _logger->error("Jaguar2: ACK responder clear refused: port 0 belongs to "
                   "a station identity (ClearStationIdentity instead)");
    return;
  }
  if (!devourer::ack::disable_verified(_device)) {
    _logger->error("Jaguar2: ACK responder disarm did not latch");
    return;
  }
  _logger->info("Jaguar2: hardware ACK responder disarmed (net_type=NoLink)");
}

bool RtlJaguar2Device::SetAmpduMode(const devourer::AmpduMode &mode) {
  /* A-MPDU TX mode (src/AmpduMode.h): record the descriptor state the TX path
   * reads and program the 8822B MAC pacing registers live. The descriptor
   * half (AGG_EN/QSEL/MAX_AGG_NUM/density/retry) is applied per-frame in
   * build_tx_block; here we set the pacing that gates net goodput. */
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    if (mode.enabled) {
      /* Aggregate-fill timer (0x0455): 0x70 bring-up default paces launches at
       * ~3 ms; 0x20 is the proven unlock. 0 = leave the default. Cliff: the
       * mode struct is responsible for staying above the ~0x08 disable floor. */
      if (mode.max_time != 0)
        _device.rtw_write8(0x0455, mode.max_time);
      /* Burst-mode gate (0x04BC BIT6, halmac sets it): clearing = +40%. */
      if (mode.clear_burst_mode)
        _device.rtw_write8(0x04BC, _device.rtw_read8(0x04BC) &
                                       static_cast<uint8_t>(~(1u << 6)));
    } else {
      /* Restore the bring-up pacing so a cleared mode leaves no residue. */
      _device.rtw_write8(0x0455, 0x70);
      _device.rtw_write8(0x04BC,
                         _device.rtw_read8(0x04BC) | (1u << 6));
    }
  }
  _ampdu = mode;
  if (mode.enabled)
    _logger->info("Jaguar2: A-MPDU mode ON (tid={} max={} density={} "
                  "{} max_time=0x{:02x} burst_clr={})",
                  mode.tid, mode.max_num, mode.density,
                  mode.no_ack ? "no-ack" : "ack", mode.max_time,
                  mode.clear_burst_mode);
  else
    _logger->info("Jaguar2: A-MPDU mode OFF (pacing restored)");
  return true;
}

void RtlJaguar2Device::ClearAmpduMode() { SetAmpduMode(devourer::AmpduMode{}); }

void RtlJaguar2Device::Init(Action_ParsedRadioPacket packetProcessor,
                            SelectedChannel channel) {
  /* esp32-cam-fpv local patch: a stop request is sticky and is NOT cleared
   * here. A StopRxLoop() that lands before this point (an adapter unplugged
   * or a transport stopped right after the RX thread started) was otherwise
   * discarded, the loop started anyway and the owner's join() hung forever.
   * The GS never restarts RX on the same object, so stopping is one-shot. */

  /* A window armed before a (re-)bring-up describes a chip state that no
   * longer exists; leaving it armed would make the next unrelated
   * GetChannelBusy() take the armed branch and report a stale period. */
  {
    std::lock_guard<std::mutex> ccx(busy_window_mutex());
    busy_window_reset();
  }
  /* Likewise a station arm: a re-Init of a live session clears an arm this
   * object holds before the bring-up below; one whose clear does not verify
   * stays recorded for ClearStationIdentity (StationArm::retire). */
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _station_ready = false;
    _station.retire(_device, _logger, "Jaguar2");
  }
  _channel = channel;
  bring_up(channel);
  _rx_bw_code.store(channel_width_to_bw_code(channel.ChannelWidth),
                    std::memory_order_relaxed);

  /* DEVOURER_BF_ARM_BFEE=aa:bb:cc:dd:ee:ff — beamforming self-sounding
   * (beamformee side), Jaguar-2 variant. Arms the hardware CSI responder to
   * reply to NDPA+NDP from the given beamformer MAC with a VHT Compressed
   * Beamforming report, no association. Uses the shared MAC recipe with the
   * Jaguar-2/3 config (0xDB, 16-bit CSI param, RX-filter + own-AID gates) —
   * kBfeeJaguar23 is transcribed from the vendor hal_txbf_8822b_enter(), i.e.
   * it IS the 8822B recipe. Must come after bring_up: the recipe RMWs the
   * RXFLTMAP registers init_wmac_cfg writes. See BeamformingSounder.h. */
  if (_cfg.bf.beamformee_of) {
    const uint8_t *mac = _cfg.bf.beamformee_of->data();
    /* Jaguar-2 bring-up never programs the self-MAC (0x0610), so the NDPA
     * RA has nothing to match. Give the beamformee a known identity here so
     * the sounder can address it; log it for the test harness. */
    static const uint8_t kBfeeMac[6] = {0x00, 0xe0, 0x4c, 0x88, 0x22, 0xbb};
    if (devourer::own_addr_identity_conflict(_cfg, kBfeeMac))
      throw std::runtime_error(
          "Jaguar2: rx.own_addr_only cannot serve a beamformee and an ACK "
          "responder on different addresses (one MACID); give the responder "
          "the beamformee address 00:e0:4c:88:22:bb");
    for (uint16_t i = 0; i < 6; ++i)
      _device.rtw_write8(0x0610 + i, kBfeeMac[i]);
    /* bf.mu upgrades the responder to an MU beamformee, whose report appends
     * the per-subcarrier delta-SNR (MU Exclusive Beamforming Report) the SU
     * report omits. */
    if (_cfg.bf.mu) {
      devourer::bf::arm_beamformee_mu(_device, mac, devourer::bf::kBfeeJaguar23);
      _logger->info("Jaguar2 BF MU-beamformee armed for beamformer "
                    "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} — "
                    "beamformee MAC 00:e0:4c:88:22:bb",
                    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
      devourer::bf::arm_beamformee(_device, mac, devourer::bf::kBfeeJaguar23);
      _logger->info("Jaguar2 BF beamformee armed for beamformer "
                    "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} — "
                    "beamformee MAC 00:e0:4c:88:22:bb",
                    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
  }

  if (_cfg.rx.ack_responder &&
      !SetAckResponder(*_cfg.rx.ack_responder)) /* DEVOURER_ACK_RESPONDER */
    throw std::runtime_error(
        "Jaguar2: configured ACK responder could not be armed");
  apply_replay_wseq();

  if (_cfg.debug.bb_dump) {
    /* Full BB/RF register dump in the vendor rtw_proc format for canary diff
     * against the kernel driver (tests/jaguar2_rx_canary.sh). */
    for (uint32_t a = 0x0; a <= 0x7fc; a += 0x10)
      _logger->info("BBDUMP 0x{:04x} 0x{:08x} 0x{:08x} 0x{:08x} 0x{:08x}", a,
                    _device.rtw_read32(a), _device.rtw_read32(a + 4),
                    _device.rtw_read32(a + 8), _device.rtw_read32(a + 12));
    for (uint32_t a = 0x800; a <= 0x2ffc; a += 0x10)
      _logger->info("BBDUMP 0x{:04x} 0x{:08x} 0x{:08x} 0x{:08x} 0x{:08x}", a,
                    _device.rtw_read32(a), _device.rtw_read32(a + 4),
                    _device.rtw_read32(a + 8), _device.rtw_read32(a + 12));
    for (uint32_t r = 0x0; r <= 0xff; r++)
      _logger->info("RFDUMP 0x{:02x} A=0x{:05x} B=0x{:05x}", r,
                    _hal.dbg_rf_read(0, r), _hal.dbg_rf_read(1, r));
  }

  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _station_ready = true; /* every port-0 write of this bring-up is done */
  }
  start_rx_loop(std::move(packetProcessor), false);
}

void RtlJaguar2Device::StartRxLoop(Action_ParsedRadioPacket packetProcessor) {
  /* esp32-cam-fpv local patch: honour a pending stop instead of clearing it
   * as stale (see the note at Init). */
  start_rx_loop(std::move(packetProcessor), false);
}

void RtlJaguar2Device::start_rx_loop(Action_ParsedRadioPacket packetProcessor, bool clear_stale) {
  _rx_loop_started = true; /* esp32-cam-fpv local patch: see IRadio */
  /* A signal has already landed: skip the setup below rather than build it
   * for a loop whose own predicate would exit on its first pass. */
  if (g_devourer_should_stop)
    return;

  _packetProcessor = std::move(packetProcessor);

  if (clear_stale) {
    _rx_stop = false;
  } else if (_rx_stop) {
    /* Stop requested during Init must prevent its receive loop from starting */
    return;
  }

  /* Start the DIG thread: track IGI to the false-alarm rate so weak signals are
   * caught without an FA storm (a fixed IGI can't span the range). */
  _dig_stop = false;
  if (!_cfg.tuning.skip_dig) {
    _dig_thread = std::thread([this] {
      uint64_t skipped = 0;
      while (!_dig_stop && !g_devourer_should_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        /* A control-transfer read can race the async bulk-IN and throw under
         * RX load (the same hazard the CFO tracker guards below). Uncaught on
         * this thread it is std::terminate - it killed an 8812BU AP mid-way
         * through a 14-20 Mbit/s uplink. DIG is a tracking loop: a failed
         * tick is skipped, counted, and the next one re-reads everything. */
        try {
          _hal.dig_step();
        } catch (const std::exception &e) {
          if (skipped++ % 100 == 0)
            _logger->warn("Jaguar2 DIG: tick skipped after a failed register "
                          "access ({}), {} so far", e.what(), skipped);
        }
      }
    });
    _logger->info("RtlJaguar2Device: DIG thread started");
  }

  /* DEVOURER_RX_CSI_MASK / DEVOURER_RX_NBI — RX-side per-subcarrier masking
   * (receive-equalizer CSI mask / narrowband notch). Applied after the channel
   * set so it is the final word for a single-channel capture. See ToneMask.h. */
  devourer::tonemask::apply(
      _device, _logger, devourer::tonemask::Family::AC2_8822B, _channel, 2,
      _cfg.rx.csi_mask ? _cfg.rx.csi_mask->c_str() : nullptr,
      _cfg.rx.nbi ? _cfg.rx.nbi->c_str() : nullptr);
  if (_cfg.rx.csi_mask || _cfg.rx.nbi)
    _hal.note_tone_mask_armed();

  /* rx.own_addr_only passes only unicast to MACID, which this bring-up never
   * programs: say so if nothing has armed an identity by now. */
  static constexpr uint8_t kNoMac[6] = {};
  if (_cfg.rx.own_addr_only && devourer::ack::macid_is(_device, kNoMac))
    _logger->warn("Jaguar2: rx.own_addr_only with MACID 00:00:00:00:00:00: no "
                  "unicast passes until SetAckResponder or a station or beacon "
                  "arm sets an identity");

  _logger->info("RtlJaguar2Device: entering RX loop (ch={})", _channel.Channel);

  /* Closed-loop CFO tracking on the receiver (#217): tick the controller on a
   * ~2 s cadence from the RX loop. The crystal-cap fields (0x24[30:25] +
   * 0x28[6:1]) are written READ-FREE from bases cached before the RX flood —
   * a control-transfer read races the async bulk-IN and throws under load. */
  uint32_t r24_base = 0, r28_base = 0;
  bool cfo_ok = false;
  if (_cfg.tuning.cfo_track) {
    try {
      r24_base = _device.rtw_read<uint32_t>(0x0024) & ~0x7E000000u;
      r28_base = _device.rtw_read<uint32_t>(0x0028) & ~0x0000007Eu;
      cfo_ok = true;
    } catch (...) {
      _logger->info("Jaguar2 cfo.track: AFE base read failed — disabled");
    }
  }
  auto cfo_next = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  auto cfo_tick = [&]() {
    if (!cfo_ok || std::chrono::steady_clock::now() < cfo_next)
      return;
    cfo_next += std::chrono::seconds(2);
    double avg_khz = 0;
    const int cur = _xtal_cap < 0 ? 0x20 : _xtal_cap;
    const int nc = _cfo.step(cur, 0x3f, &avg_khz); /* 6-bit on Jaguar2 */
    DVR_DEBUG(_logger, "Jaguar2 cfo.track tick: cfo~{} (raw*2.5) cap=0x{:02x} {}",
              static_cast<int>(avg_khz), cur, nc >= 0 ? "step" : "hold");
    if (nc >= 0) {
      try {
        const uint32_t c = static_cast<uint32_t>(nc);
        _device.rtw_write<uint32_t>(0x0024, r24_base | (c << 25));
        _device.rtw_write<uint32_t>(0x0028, r28_base | (c << 1));
        _xtal_cap = nc;
        _logger->info("Jaguar2 cfo.track: cfo~{} (raw*2.5) xtal_cap=0x{:02x}",
                      static_cast<int>(avg_khz), _xtal_cap);
      } catch (...) {
      }
    }
  };

  /* RX loop: async bulk-IN URB queue; walk the aggregated 8822B RX descriptors
   * per completion and hand each PSDU to the packet processor. */
  uint64_t frames = 0, reads = 0;
  long long parse_aborts = 0;
  auto on_data = [&](const uint8_t *data, int n) {
    cfo_tick();
    if (++reads <= 8)
      _logger->info("Jaguar2 RX: completion #{} -> {} bytes", reads, n);
    uint32_t off = 0;
    while (off + jaguar2::RXDESC_SIZE_8822B <= static_cast<uint32_t>(n)) {
      jaguar2::Rx8822bFrame f{};
      if (!jaguar2::parse_rx_8822b(data + off, static_cast<size_t>(n) - off,
                                   f)) {
        devourer::emit_rx_parse_abort(_logger->events(), data + off,
                                      static_cast<size_t>(n) - off, off, n,
                                      f.frame_len, f.drvinfo_size, f.shift,
                                      parse_aborts);
        break;
      }
      if (_packetProcessor) {
        Packet p{};
        p.RxAtrib.pkt_len = static_cast<uint16_t>(f.frame_len);
        p.RxAtrib.crc_err = f.crc_err;
        p.RxAtrib.icv_err = f.icv_err;
        p.RxAtrib.data_rate = f.rx_rate;
        p.RxAtrib.tsfl = f.tsfl;
        p.RxAtrib.paggr = f.paggr;
        p.RxAtrib.ppdu_cnt = f.ppdu_cnt;
        p.RxAtrib.drvinfo_sz = static_cast<uint8_t>(f.drvinfo_size);
        p.RxAtrib.shift_sz = f.shift;
        /* RX desc word2 BIT(28) (GET_RX_DESC_C2H, halmac_rx_desc_nic.h:230) marks
         * a firmware C2H report, not an 802.11 frame. Tag it so the processor
         * skips the SA/frame path (the vendor routes C2H to its own handler and
         * never treats it as a recvframe). Mirrors the Jaguar-1/-3 RX loops. */
        const bool is_c2h = (data[off + 11] & 0x10) != 0;
        p.RxAtrib.pkt_rpt_type = is_c2h ? RX_PACKET_TYPE::C2H_PACKET
                                        : RX_PACKET_TYPE::NORMAL_RX;
        /* CCX TX report (DEVOURER_TX_REPORT / SPE_RPT feedback): the halmac
         * C2H pkt 0xFF/0x0F carries per-frame delivery + retry count —
         * decode + emit tx.report (src/TxReport.h). */
        if (is_c2h && devourer::is_ccx_halmac(f.frame, f.frame_len))
          DeliverTxReport(_logger->events(),
                          devourer::parse_ccx_halmac(f.frame, f.frame_len),
                          "halmac");
        /* Per-frame RSSI/SNR/EVM from the jgr2 PHY-status (present when
         * APP_PHYSTS is on, i.e. drvinfo carries the 32-byte report). CCK rates
         * (DESC_RATE1M..11M = 0..3) use type0, everything else type1. C2H has no
         * phy-status (drvinfo=0), so the size guard already skips it.
         * REG_RX_DRVINFO_SZ (0x060F) is a GLOBAL register, so the 32 drvinfo
         * bytes are reserved on EVERY frame while the PHY writes a report only
         * where the descriptor's PHYST bit (DW0 bit 26, f.physt) is set —
         * on an A-MPDU's other subframes the area holds bytes left by an
         * earlier frame, and parsing them anyway decodes garbage as
         * rssi/snr/evm/cfo_tail. cfo_tail is the one that does damage: it
         * steers the closed-loop XtalCap crystal trim below. */
        PhyStsFill phy = PhyStsFill::None;
        if (!is_c2h && f.physt && f.drvinfo_size >= 28)
          phy = jaguar2::parse_phy_sts_jgr2(
              data + off + jaguar2::RXDESC_SIZE_8822B, f.drvinfo_size,
              f.rx_rate <= 3, _rx_bw_code.load(std::memory_order_relaxed),
              p.RxAtrib);
        /* The RAW descriptor bit, matching the field's meaning on Jaguar1 /
         * Jaguar3 / RTL8733B; `phy` says which fields are safe to fold. */
        p.RxAtrib.physt = f.physt;
        p.Data =
            std::span<uint8_t>(const_cast<uint8_t *>(f.frame), f.frame_len);
        if (!p.RxAtrib.crc_err && phy != PhyStsFill::None) {
          _rxq.add(p.RxAtrib.rssi[0], p.RxAtrib.snr[0], p.RxAtrib.evm[0]);
          _rxpaths.add(p.RxAtrib.rssi, p.RxAtrib.snr, p.RxAtrib.evm,
                       _variant == jaguar2::ChipVariant::C8821C ? 1 : 2);
          /* cfo_tail lives only in the type1 layout; the 0 a CCK report leaves
           * would pull the tracker's average below its enable threshold. */
          if (_cfg.tuning.cfo_track && phy == PhyStsFill::Full)
            _cfo.add(p.RxAtrib.cfo_tail); /* closed-loop CFO input (#217) */
        }
        _packetProcessor(p);
      }
      ++frames;
      if (f.next_offset == 0)
        break;
      off += f.next_offset;
    }
  };
  /* ≤16 KB per URB — some MediaTek Android xhci hosts never complete larger
   * bulk-IN reads (OpenIPC/PixelPilot#6; see DeviceConfig::Rx::urb_bytes).
   * Paired with the ≤16 KB agg threshold in HalmacJaguar2MacInit::init_usb_cfg
   * so an aggregate never spans two URBs and breaks the next_offset walk. */
  int rx_urb_bytes = _cfg.rx.urb_bytes.value_or(16 * 1024);
  if (rx_urb_bytes < 4096)
    rx_urb_bytes = 4096;
  struct RunningGuard {
    std::atomic<bool> &f;
    explicit RunningGuard(std::atomic<bool> &flag) : f(flag) { f = true; }
    ~RunningGuard() { f = false; }
  } running_guard{_rx_running};
  _device.bulk_read_async_loop(rx_urb_bytes, 8, on_data, [this]() -> bool {
    return _rx_stop || g_devourer_should_stop;
  });
  stop_dig();
  _logger->info("RtlJaguar2Device: RX loop exited ({} frames, {} reads)", frames,
                reads);
}

/* PCIe teardown. This generation leaves the chip powered after Stop() on
 * USB (the beacon keeps airing until re-enumeration), but over PCIe the
 * chip's RX DMA keeps fetching buffer descriptors from the slab the
 * transport is about to unmap: the 8822BE logged an IOMMU read fault at the
 * RXBD ring IOVA on every session exit until this ran. rtw88's order:
 * rtw_pci_stop (interrupts off, rings reset) then rtw_mac_power_off — the
 * card-disable sequence is what stops the DMA engine, so it runs here after
 * the RX reap loop has returned. Idempotent; USB is untouched. */
void RtlJaguar2Device::pcie_quiesce() {
  if (_device.is_usb() || _pcie_quiesced || !_brought_up)
    return;
  _rx_stop = true;
  for (int i = 0; i < 200 && _rx_running.load(); i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (_rx_running.load())
    _logger->warn("Jaguar2 PCIe: RX loop still running after 2 s — stopping "
                  "DMA under it");
  try {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _device.rtw_write32(0x0608, 0);    /* RCR: accept nothing more */
    _device.rtw_write16(0x0100, 0);    /* CR: MACRXEN/MACTXEN off */
    _hal.power_off();                  /* card-disable: TRX DMA stops */
    _device.rtw_write32(0x00B0, 0);    /* HIMR0: no further RX interrupts */
  } catch (const std::exception &e) {
    /* Left un-marked so the destructor's call retries the card-disable. */
    _logger->warn("Jaguar2 PCIe: quiesce incomplete: {}", e.what());
    return;
  }
  _pcie_quiesced = true;
  _logger->info("Jaguar2 PCIe: DMA quiesced (card-disable) before transport teardown");
}

void RtlJaguar2Device::stop_dig() {
  _dig_stop = true;
  if (_dig_thread.joinable())
    _dig_thread.join();
}

void RtlJaguar2Device::InitWrite(SelectedChannel channel) {
  /* A window armed before a (re-)bring-up describes a chip state that no
   * longer exists; leaving it armed would make the next unrelated
   * GetChannelBusy() take the armed branch and report a stale period. */
  {
    std::lock_guard<std::mutex> ccx(busy_window_mutex());
    busy_window_reset();
  }
  /* Likewise a station arm: a re-Init of a live session clears an arm this
   * object holds before the bring-up below; one whose clear does not verify
   * stays recorded for ClearStationIdentity (StationArm::retire). */
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _station_ready = false;
    _station.retire(_device, _logger, "Jaguar2");
  }
  _channel = channel;
  /* TX shares the full cold bring-up (config_trx_mode enables the TX antenna
   * paths, enable_rx sets CR MACTXEN). The chip transmits at its
   * efuse/table-calibrated TXAGC; DEVOURER_TX_PWR=0xNN forces a flat reference
   * (SDR-visibility debug knob). */
  bring_up(channel);
  _rx_bw_code.store(channel_width_to_bw_code(channel.ChannelWidth),
                    std::memory_order_relaxed);
  /* DEVOURER_TX_PWR=0xNN forces a flat per-rate TXAGC reference (SDR-visibility
   * debug knob) over the efuse-calibrated level bring_up applied — routed
   * through the runtime flat-override knob so it composes with the offset and
   * shows up in GetTxPowerState. */
  if (_cfg.tx.power_index)
    SetTxPowerIndexOverride(*_cfg.tx.power_index & 0x3f);
  /* DEVOURER_BF_ARM_SOUNDER — beamforming self-sounding (beamformer side):
   * arm the MAC's hardware sounding engine so a TX-descriptor-marked NDPA
   * (DEVOURER_TX_NDPA=1) is followed by a hardware-generated NDP. The MAC
   * sounding registers are family-neutral (BeamformingSounder.h); the
   * sounding-protocol control byte is 0xDB (hal_txbf_8822b_enter — Jaguar-1
   * uses 0xCB). No RF mode-table poke here, unlike Jaguar-3: the vendor's
   * hal_txbf_8822b_rf_mode() body is entirely #if 0'd out. */
  if (_cfg.bf.arm_sounder || _cfg.bf.sounder_self_mac) {
    /* Jaguar-2 bring-up never programs the self-MAC (0x0610); the sounding
     * engine matches the injected NDPA's TA against it before firing the NDP.
     * bf.sounder_self_mac programs that MAC (use the NDPA TA the caller
     * injects — the txdemo's canonical SA); unset leaves it unprogrammed
     * (Jaguar-1 semantics). */
    if (_cfg.bf.sounder_self_mac) {
      const uint8_t *m = _cfg.bf.sounder_self_mac->data();
      for (uint16_t i = 0; i < 6; ++i)
        _device.rtw_write8(0x0610 + i, m[i]);
      _logger->info("Jaguar2 BF sounder: self-MAC programmed to "
                    "{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
                    m[0], m[1], m[2], m[3], m[4], m[5]);
    }
    devourer::bf::arm_sounder(_device, /*snd_ptcl_ctrl=*/0xDB);
    _logger->info("Jaguar2 BF sounder armed (beamformer side)");
  }
  /* DEVOURER_CW_TONE — radiate a bare RF LO carrier at the channel center (MP
   * single-tone). The channel was tuned in bring_up, so the LO sits at the
   * center frequency. DEVOURER_CW_TONE_GAIN=0..31 sets RF 0x00[4:0]. */
  if (_cfg.tx.cw_tone)
    StartCwTone(_cfg.tx.cw_tone_gain & 0x1F);
  if (_cfg.rx.ack_responder &&
      !SetAckResponder(*_cfg.rx.ack_responder)) /* DEVOURER_ACK_RESPONDER */
    throw std::runtime_error(
        "Jaguar2: configured ACK responder could not be armed");
  if (_cfg.tx.ampdu)
    SetAmpduMode(*_cfg.tx.ampdu); /* DEVOURER_TX_AMPDU_MODE */
  apply_replay_wseq();
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _station_ready = true; /* every port-0 write of this bring-up is done */
  }
  _logger->info("Jaguar2: ready for TX (monitor inject, ch={})",
                channel.Channel);
}

/* MP single-tone (CW carrier), Jaguar2 path A. Ported from the vendor
 * hal_mpt_SetSingleToneTx() 8822B / 8821C branches: disable the OFDM/CCK
 * modulators, force RF path A into TX mode at `gain`, enable the LO, and set the
 * per-variant RFE pinmux so the TX path is keyed — leaving a clean local-
 * oscillator carrier at the tuned channel center. The 1T1R 8821C differs from
 * the 2T2R 8822B in the RFE pinmux and in the LO-enable register (RF 0x75[16] in
 * 2.4 GHz BTG mode vs RF 0x58[1]); both branch on _variant below. The pre-tone
 * RF/RFE state is snapshotted for StopCwTone(). */
void RtlJaguar2Device::StartCwTone(uint8_t gain) {
  if (_cw_active)
    return;

  /* RF register addresses (named locally — the Jaguar2 HAL is self-contained and
   * does not pull in Hal8812PhyReg.h). RFREGOFFSETMASK (0xFFFFF) reads/writes
   * the full 20-bit RF register. */
  constexpr uint32_t RF_AC = 0x00;             /* RF mode / gain */
  constexpr uint32_t RF_LNA_LOW_GAIN_3 = 0x58; /* RF LO enable (bit1) */
  /* BB registers. */
  constexpr uint16_t REG_OFDMCCKEN = 0x808;
  constexpr uint16_t rA_RFE_Pinmux = 0xCB0;
  constexpr uint16_t rB_RFE_Pinmux = 0xEB0;
  constexpr uint16_t rA_RFE_Inverse = 0xCBC;
  constexpr uint16_t rB_RFE_Inverse = 0xEBC;
  constexpr uint32_t bMaskDWord = 0xFFFFFFFF;
  constexpr uint32_t bMaskLWord = 0x0000FFFF;

  /* Snapshot for a clean restore: RF 0x00 (full 20-bit) + the four RFE-pinmux
   * words (BB reads are full-dword via rtw_read32). */
  _cw_rf00 = _hal.dbg_rf_read(/*path A*/ 0, RF_AC);
  _cw_bb[0] = _device.rtw_read32(rA_RFE_Pinmux);
  _cw_bb[1] = _device.rtw_read32(rB_RFE_Pinmux);
  _cw_bb[2] = _device.rtw_read32(rA_RFE_Pinmux + 4);
  _cw_bb[3] = _device.rtw_read32(rB_RFE_Pinmux + 4);

  /* Disable OFDM + CCK modulators (0x808[29:28] = 0). */
  _device.phy_set_bb_reg(REG_OFDMCCKEN, (1u << 28) | (1u << 29), 0x0);

  /* RF path A -> TX mode (0x00[19:16]=2), gain index (0x00[4:0]). */
  _hal.dbg_rf_set(/*path A*/ 0, RF_AC, 0xF0000, 0x2);
  _hal.dbg_rf_set(/*path A*/ 0, RF_AC, 0x1F, gain & 0x1F);

  const bool is_8821c = _variant == jaguar2::ChipVariant::C8821C;
  if (is_8821c) {
    /* 8821C (1T1R) LO enable: on 2.4 GHz the RF is in BTG (shared BT/G-band)
     * mode and the LO gate is RF 0x75[16]; on 5 GHz it is the normal RF 0x58[1]
     * (hal_mpt_SetSingleToneTx 8821C branch). */
    if (_channel.Channel <= 14)
      _hal.dbg_rf_set(/*path A*/ 0, 0x75, (1u << 16), 0x1);
    else
      _hal.dbg_rf_set(/*path A*/ 0, RF_LNA_LOW_GAIN_3, (1u << 1), 0x1);
    /* 8821C RFE pinmux — path A only. (ExternalPA_2G/5G parts also set
     * 0xCB4[0xA00000]=0x1; this HAL doesn't expose those flags and the validated
     * CF-811AC has no external PA, so that optional write is skipped.) */
    _device.phy_set_bb_reg(rA_RFE_Pinmux, 0xF0F0, 0x707);
  } else {
    /* 8822B LO enable (RF 0x58[1]) + RFE pinmux + inverse to force the TX path. */
    _hal.dbg_rf_set(/*path A*/ 0, RF_LNA_LOW_GAIN_3, (1u << 1), 0x1);
    _device.phy_set_bb_reg(rA_RFE_Pinmux, bMaskDWord, 0x77777777);
    _device.phy_set_bb_reg(rB_RFE_Pinmux, bMaskDWord, 0x77777777);
    _device.phy_set_bb_reg(rA_RFE_Pinmux + 4, bMaskLWord, 0x7777);
    _device.phy_set_bb_reg(rB_RFE_Pinmux + 4, bMaskLWord, 0x7777);
    _device.phy_set_bb_reg(rA_RFE_Inverse, 0xFFF, 0xb);
    _device.phy_set_bb_reg(rB_RFE_Inverse, 0xFFF, 0x830);
  }

  _cw_active = true;
  _logger->info("CW single-tone armed @ ch{} gain={} ({})", _channel.Channel,
                static_cast<int>(gain & 0x1F), is_8821c ? "8821C" : "8822B");
}

/* Mirror of the vendor STOP path: re-enable OFDM/CCK, restore RF 0x00 and the
 * RFE-pinmux words captured in StartCwTone(), disable the LO, and clear the
 * 8822B RFE-inverse pins. */
void RtlJaguar2Device::StopCwTone() {
  if (!_cw_active)
    return;

  constexpr uint32_t RF_AC = 0x00;
  constexpr uint32_t RF_LNA_LOW_GAIN_3 = 0x58;
  constexpr uint32_t RF_OFFSET_MASK = 0x000FFFFF;
  constexpr uint16_t REG_OFDMCCKEN = 0x808;
  constexpr uint16_t rA_RFE_Pinmux = 0xCB0;
  constexpr uint16_t rB_RFE_Pinmux = 0xEB0;
  constexpr uint16_t rA_RFE_Inverse = 0xCBC;
  constexpr uint16_t rB_RFE_Inverse = 0xEBC;
  constexpr uint32_t bMaskDWord = 0xFFFFFFFF;

  _device.phy_set_bb_reg(REG_OFDMCCKEN, (1u << 28) | (1u << 29), 0x3);
  _device.phy_set_bb_reg(rA_RFE_Pinmux, bMaskDWord, _cw_bb[0]);
  _device.phy_set_bb_reg(rB_RFE_Pinmux, bMaskDWord, _cw_bb[1]);
  _device.phy_set_bb_reg(rA_RFE_Pinmux + 4, bMaskDWord, _cw_bb[2]);
  _device.phy_set_bb_reg(rB_RFE_Pinmux + 4, bMaskDWord, _cw_bb[3]);
  _hal.dbg_rf_set(/*path A*/ 0, RF_AC, RF_OFFSET_MASK, _cw_rf00);
  if (_variant == jaguar2::ChipVariant::C8821C) {
    /* 8821C: disable both LO gates (BTG RF 0x75[16] + normal RF 0x58[1]); no
     * RFE-inverse to restore. */
    _hal.dbg_rf_set(/*path A*/ 0, 0x75, (1u << 16), 0x0);
    _hal.dbg_rf_set(/*path A*/ 0, RF_LNA_LOW_GAIN_3, (1u << 1), 0x0);
  } else {
    _hal.dbg_rf_set(/*path A*/ 0, RF_LNA_LOW_GAIN_3, (1u << 1), 0x0);
    _device.phy_set_bb_reg(rA_RFE_Inverse, 0xFFF, 0x0);
    _device.phy_set_bb_reg(rB_RFE_Inverse, 0xFFF, 0x0);
  }

  _cw_active = false;
  _logger->info("CW single-tone stopped — chip restored");
}

/* Modulated continuous TX. On Jaguar2 the vendor 0x914 continuous-TX register
 * mode wedges the USB TX FIFO (bulk-OUT NAKs) rather than holding a carrier, so
 * the hardware-continuous path is NOT engaged here (unlike Jaguar1). Instead we
 * apply the rate and let the caller's back-to-back send_packet loop
 * (DEVOURER_TX_GAP_US=0) supply the modulated stimulus at beacon duty — enough
 * for the link probe's per-frame SNR/EVM read. True 100%-duty HW continuous on
 * Jaguar2 is a documented follow-up (needs the FIFO-safe MP setup). */
void RtlJaguar2Device::StartContinuousTx(const devourer::TxMode &mode) {
  if (_cont_active)
    return;
  SetTxMode(mode);

  /* Jaguar2 HW continuous TX. Setting 0x914[18:16]=1 alone wedges the USB TX
   * FIFO; the missing piece is rCCAonSec (0x838)=0x6d (the vendor sets it before
   * continuous mode, ioctl_mp.c). With it, the 0x914 continuous mode radiates a
   * 100%-duty modulated carrier from BB state (SDR-verified: flat ~18 MHz OFDM
   * block) — no send_packet feed required (the demo idle-holds). */
  constexpr uint16_t REG_RFMOD = 0x800;       /* bOFDMEn = bit25 */
  constexpr uint16_t REG_CCK0_SYSTEM = 0xa00; /* [1:0]=BBmode, [3]=scramble */
  constexpr uint16_t REG_CCAonSec = 0x838;
  constexpr uint16_t REG_CONT_TX = 0x914;     /* [18:16] = OFDM_TX_MODE */

  _cont_cca838 = _device.rtw_read32(REG_CCAonSec);
  _device.phy_set_bb_reg(REG_CCAonSec, 0xff, 0x6d);
  if (!(_device.rtw_read32(REG_RFMOD) & 0x2000000u))
    _device.phy_set_bb_reg(REG_RFMOD, 0x2000000u, 1); /* OFDM block on */
  _device.phy_set_bb_reg(REG_CCK0_SYSTEM, 0x3u, 0);   /* CCK test mode off */
  _device.phy_set_bb_reg(REG_CCK0_SYSTEM, 0x8u, 1);   /* scrambler on */
  _device.phy_set_bb_reg(REG_CONT_TX, (7u << 16), 0x1); /* OFDM_ContinuousTx */

  _cont_active = true;
  _logger->info("Modulated continuous TX armed @ ch{} (Jaguar2 HW 100%%-duty "
                "carrier; idle-hold, StopContinuousTx to end)",
                _channel.Channel);
}

void RtlJaguar2Device::StopContinuousTx() {
  if (!_cont_active)
    return;
  constexpr uint16_t REG_CONT_TX = 0x914;
  constexpr uint16_t REG_PMAC_RESET = 0x100; /* bBBResetB = bit8 */
  constexpr uint16_t REG_CCAonSec = 0x838;

  _device.phy_set_bb_reg(REG_CONT_TX, (7u << 16), 0x0);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  _device.phy_set_bb_reg(REG_PMAC_RESET, 0x100u, 0x0);
  _device.phy_set_bb_reg(REG_PMAC_RESET, 0x100u, 0x1);
  _device.phy_set_bb_reg(REG_CCAonSec, 0xff, _cont_cca838 & 0xff);
  _cont_active = false;
  _logger->info("Modulated continuous TX stopped — chip restored");
}

void RtlJaguar2Device::SetMonitorChannel(SelectedChannel channel) {
  /* A window armed before this retune would integrate across the channel
   * change and report the blend as one channel's occupancy. */
  /* Serialize against the thermal-track tick's RF-window read. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  /* The note must not be able to land before a concurrent arm that then
   * commits while this tune runs. _reg_mu above is what spans the tune, and
   * with_ccx takes _reg_mu BEFORE this lock, so an arm cannot interleave.
   * Ordering is always the family's register lock first, then this one. */
  std::lock_guard<std::mutex> ccx(busy_window_mutex());
  busy_window_note_retune();
  _channel = channel;
  /* Retune the RF/BB to the new channel. set_channel_bw is a pure tune (RF18 +
   * bandwidth registers) — no per-channel LCK/IQK/TX-power — so it is cheap
   * enough to drive a live spectrum sweep. The stale IQK from bring-up slightly
   * degrades RX quality on the new channel but does not affect the frame-free
   * CCA/FA energy counters the sweep reads. */
  _hal.set_channel_bw(static_cast<uint8_t>(channel.Channel),
                      static_cast<uint8_t>(channel.ChannelWidth), _rfe,
                      channel.ChannelOffset);
  /* Stored after the retune. rxsc 0 is resolved against the width configured
   * when the frame is PARSED, as the vendor does (phydm_rxsc_2_bw reads the
   * current dm->band_width): a frame delivered while the retune runs uses the
   * old width, but one received before the change and delivered after this
   * store uses the new one. Nothing per-frame could do better — the RX
   * descriptor and PHY status carry no receive-time bandwidth the vendor
   * uses (Jaguar2's type1 rf_mode bits only reach a debug print; Jaguar3's
   * layout comments them out). */
  _rx_bw_code.store(channel_width_to_bw_code(channel.ChannelWidth),
                    std::memory_order_relaxed);
  /* Runtime TX-power knobs in use: re-fold them against the NEW channel's
   * efuse group so the offset stays relative to the calibrated table (TXAGC
   * registers are not per-channel — a cross-group move would otherwise keep
   * the old group's absolute level). Gated on a knob being active so the
   * legacy no-knob path stays byte-identical to the pure tune above. A caller
   * per-rate table is one of those knobs: without it here, a channel change
   * would silently revert to the calibrated shape. */
  if (_brought_up && (_tx_pwr_offset_steps != 0 || _tx_pwr_override >= 0 ||
                      _rate_diffs_on))
    apply_tx_power_current();
}

void RtlJaguar2Device::FastRetune(uint8_t channel, bool cache_rf) {
  if (channel == _channel.Channel)
    return; /* no tune, so nothing to spoil */
  /* Serialize against the thermal-track tick's RF-window read. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  /* The note must not be able to land before a concurrent arm that then
   * commits while this tune runs. _reg_mu above is what spans the tune, and
   * with_ccx takes _reg_mu BEFORE this lock, so an arm cannot interleave.
   * Ordering is always the family's register lock first, then this one. */
  std::lock_guard<std::mutex> ccx(busy_window_mutex());
  busy_window_note_retune();
  const bool band_change = (_channel.Channel <= 14) != (channel <= 14);
  if (_hal.fast_retune(channel, static_cast<uint8_t>(_channel.ChannelWidth),
                       _channel.ChannelOffset, cache_rf)) {
    _channel.Channel = channel;
    /* Only the fw fast path (DEVOURER_FASTRETUNE_FW=2) accepts a band
     * change; the firmware retunes the chip but TXAGC folding is host-side —
     * re-fold active power knobs against the new band's table (the same
     * gating SetMonitorChannel applies). */
    if (band_change && _brought_up &&
        (_tx_pwr_offset_steps != 0 || _tx_pwr_override >= 0 || _rate_diffs_on))
      apply_tx_power_current();
    return;
  }
  /* Fast path declined (band change / never tuned) — full channel set at the
   * current bandwidth + offset. */
  _channel.Channel = channel;
  _hal.set_channel_bw(channel, static_cast<uint8_t>(_channel.ChannelWidth),
                      _rfe, _channel.ChannelOffset);
}

void RtlJaguar2Device::FastSetBandwidth(ChannelWidth_t bw) {
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    /* A bandwidth change re-clocks the front end, so a window armed before it
     * was measuring a different receiver — the same argument as a retune. The
     * note sits inside _reg_mu, which spans the change, and with_ccx takes
     * _reg_mu first, so an arm cannot interleave. The fall-through to
     * SetMonitorChannel is deliberately OUTSIDE this scope: it takes both
     * locks itself. */
    std::lock_guard<std::mutex> ccx(busy_window_mutex());
    busy_window_note_retune();
    if (_hal.fast_set_bandwidth(static_cast<uint8_t>(bw))) {
      _channel.ChannelWidth = bw;
      _rx_bw_code.store(channel_width_to_bw_code(bw),
                        std::memory_order_relaxed);
      return;
    }
  }
  /* Fast path declined (40/80 endpoint, 8821C, or cold cache) — full set. */
  SetMonitorChannel(SelectedChannel{.Channel = _channel.Channel,
                                    .ChannelOffset = _channel.ChannelOffset,
                                    .ChannelWidth = bw});
}

int RtlJaguar2Device::SetXtalCap(int cap) {
  /* hal_set_crystal_cap (8822B/8821C): the 6-bit trim goes into 0x24[30:25]
   * AND 0x28[6:1] (Xo and Xi legs). cap < 0 reverts to the efuse default
   * (0xB9; 0x20 when unprogrammed). */
  uint8_t def = _hal.efuse_logical_byte(0xB9);
  if (def == 0xFF)
    def = 0x20;
  uint8_t c = cap < 0 ? def : static_cast<uint8_t>(cap & 0x3F);
  _device.phy_set_bb_reg(0x0024, 0x7E000000, c);
  _device.phy_set_bb_reg(0x0028, 0x0000007E, c);
  _xtal_cap = c;
  _logger->info("Jaguar2: crystal-cap set to 0x{:02x}{}", c,
                cap < 0 ? " (efuse default)" : "");
  return c;
}

RxEnergy RtlJaguar2Device::GetRxEnergy(bool with_nhm) {
  /* Scalar FA/CCA/IGI come from the DIG thread's cached snapshot (no USB);
   * append a fresh NHM power histogram (11AC register map). NHM's registers
   * (0x994/0x990/0x998.. + 0xfa8/0xfb4) don't overlap the DIG thread's
   * (0xc50 IGI + FA counters), so the concurrent read is race-free enough for
   * this diagnostic. */
  RxEnergy e = _hal.last_energy();
  /* The scalars above are a cached snapshot (no IO); the NHM below is the
   * expensive part, so it is the caller's choice. */
  /* Under the CCX lock together with the note — see the Jaguar1 comment: the
   * read re-arms the shared engine, so an armed busy window is spoiled by it
   * and the pair must be atomic against a concurrent arm. */
  if (with_nhm) {
    std::lock_guard<std::mutex> ccx(busy_window_mutex());
    busy_window_note_nhm_read();
    devourer::read_nhm(
      devourer::nhm_regs_11ac(), e.igi,
      [this](uint16_t a) { return _device.rtw_read<uint32_t>(a); },
      [this](uint16_t a, uint32_t m, uint32_t v) {
        _device.phy_set_bb_reg(a, m, v);
      },
      e, devourer::nhm_sample_period(ccx_tick_shift_now()),
      ccx_tick_shift_now());
  }

  /* DEVOURER_RX_NOISE_FLOOR — active/frame-free absolute floor. The
   * vendor phydm_idle_noise_measure_ac: the BB maintains an idle-time power
   * report at 0x0FF0 (path-A [7:0], path-B [15:8], sval = byte>>1); freeze it
   * (0x9E4[30]=1) for a clean read, then noise = -110 + IGI(0xC50/0xE50) + mean.
   * Wedge-free: no clock-stop and no BB/PMAC/CCK reset (unlike the 8812A/8821A
   * debug-port path), so it runs safely under live RX. Serialized on _reg_mu.
   *
   * BEST-EFFORT on the tested 8812BU (1x1 8822B cut): the report is only rarely
   * populated in devourer's monitor bring-up — most reads return the 0x80/0x00
   * "no idle sample" sentinels. Investigated: there is no vendor
   * enable step for it (the report is HW-automatic and the vendor runs the
   * measurement from a full associated init, not monitor mode); the sentinel
   * rate is channel-independent, oversampling barely helps, and pausing DIG
   * (fixing IGI) makes it worse. So this oversamples and GUARDS: 0x80/0x00 bytes
   * are dropped and >=3 live samples in a plausible band are required, else
   * valid_noise_floor stays false (never a fake dBm) — accuracy over valid-rate.
   * When it does read, it cross-matches the Jaguar1 floor within a few dB on the
   * same channel. A 2T2R 8822BU or a fuller init may populate it reliably. */
  if (_cfg.rx.abs_noise_floor) {
    std::lock_guard<std::mutex> lk(_reg_mu);
    const int paths = _hal.chip_version().rf_2t2r ? 2 : 1;
    int sum[2] = {0, 0}, cnt[2] = {0, 0};
    bool any_nonzero = false;
    for (int s = 0; s < 48; ++s) {
      _device.phy_set_bb_reg(0x09E4, 1u << 30, 1); /* freeze idle-power report */
      const uint32_t tmp = _device.rtw_read<uint32_t>(0x0FF0);
      _device.phy_set_bb_reg(0x09E4, 1u << 30, 0); /* resume 5-us updates */
      for (int p = 0; p < paths; ++p) {
        const uint8_t byte = (tmp >> (8 * p)) & 0xff;
        if (byte == 0x80 || byte == 0x00) /* "no idle sample" sentinels */
          continue;
        any_nonzero = true;
        sum[p] += static_cast<int8_t>(byte) >> 1;
        ++cnt[p];
      }
    }
    const bool ok = any_nonzero && cnt[0] >= 3 && (paths == 1 || cnt[1] >= 3);
    if (ok) {
      int noise = -110 + (_device.rtw_read8(0x0C50) & 0x7f) + sum[0] / cnt[0];
      if (paths == 2)
        noise = (noise + (-110 + (_device.rtw_read8(0x0E50) & 0x7f) +
                          sum[1] / cnt[1])) /
                2;
      if (noise <= -70 && noise >= -105) { /* plausible idle-floor band; a read
                                              outside it is interference or a bad
                                              report sample, not the idle floor */
        e.abs_noise_floor_dbm = static_cast<int8_t>(noise);
        e.valid_noise_floor = true;
      }
    }
  }
  return e;
}

devourer::TxPowerCaps RtlJaguar2Device::GetTxPowerCaps() {
  devourer::TxPowerCaps caps;
  caps.supported = true;
  caps.index_max = 63;
  caps.step_qdb = 2; /* 0.5 dB per TXAGC index step */
  /* On-air slope (tests/txpwr_offset_onair.sh): 8822BU 0.488, 8821CU
   * 0.581 dB/idx @ ch36 — nominal confirmed. */
  caps.step_measured = true;
  caps.offset_min_qdb = -126;
  caps.offset_max_qdb = 126;
  /* Per-rate indices are computed in software and written to the 0x1d00/0x1d80
   * TXAGC block, so a caller table replaces the efuse walk at no per-frame
   * cost — but at the family's 0.5 dB resolution, not the caller's qdB. */
  caps.rate_diffs = true;
  caps.rate_diffs_hw_table = true;
  /* On-air (tests/txpwr_rate_diffs_onair.sh): 8822BU -9.0 dB for a -32 qdB
   * MCS0 trim vs -8.0 nominal, 6M unmoved. */
  caps.rate_diffs_measured = true;
  return caps;
}

int RtlJaguar2Device::SetTxPowerOffsetQdb(int qdb) {
  /* Serialize the TXAGC write + shadow update against the thermal tick, which
   * reads the OFDM shadow for its MIX_MODE headroom. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_cw_active) {
    _logger->warn("SetTxPowerOffsetQdb refused: CW tone active (TXAGC does "
                  "not modulate a bare LO carrier)");
    return 0;
  }
  int steps = 0;
  const int applied = devourer::quantize_offset_qdb(qdb, GetTxPowerCaps(),
                                                    &steps);
  _tx_pwr_offset_steps = steps;
  if (_brought_up)
    apply_tx_power_current();
  _logger->info("TX-power offset: {} qdB requested -> {} qdB applied "
                "({} steps){}",
                qdb, applied, steps,
                _brought_up ? "" : " (recorded; applies at bring-up)");
  return applied;
}

void RtlJaguar2Device::SetTxPowerIndexOverride(int idx) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_cw_active) {
    _logger->warn("SetTxPowerIndexOverride refused: CW tone active");
    return;
  }
  _tx_pwr_override = idx < 0 ? -1 : (idx > 63 ? 63 : idx);
  if (_brought_up)
    apply_tx_power_current();
}

bool RtlJaguar2Device::SetTxPowerRateDiffs(
    const std::optional<devourer::TxRateDiffsQdb> &diffs) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_cw_active) {
    _logger->warn("SetTxPowerRateDiffs refused: CW tone active");
    return false;
  }
  _rate_diffs = devourer::clamp_rate_diffs(diffs);
  _rate_diffs_on = _rate_diffs.has_value();
  if (_rate_diffs)
    /* Report the APPLIED values: this family quantizes to 0.5 dB, so an odd
     * qdB rounds and a table measured on a 0.25 dB part will not replay
     * verbatim here. */
    _logger->info("TX-power per-rate diffs set (cck {} legacy {} mcs0 {} "
                  "mcs7 {} qdB -> {} {} {} {} index steps)",
                  _rate_diffs->cck, _rate_diffs->legacy, _rate_diffs->mcs[0],
                  _rate_diffs->mcs[7],
                  devourer::rate_diff_steps(_rate_diffs->cck, 2),
                  devourer::rate_diff_steps(_rate_diffs->legacy, 2),
                  devourer::rate_diff_steps(_rate_diffs->mcs[0], 2),
                  devourer::rate_diff_steps(_rate_diffs->mcs[7], 2));
  else
    _logger->info("TX-power per-rate diffs cleared (efuse walk restored)");
  if (_brought_up)
    apply_tx_power_current();
  return true;
}

bool RtlJaguar2Device::ReApplyTxPower() {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (!_brought_up || _cw_active)
    return false;
  apply_tx_power_current();
  return true;
}

devourer::TxPowerState RtlJaguar2Device::GetTxPowerState() {
  devourer::TxPowerState s;
  s.valid = true;
  s.flat_index = static_cast<int16_t>(_tx_pwr_override.load());
  s.offset_steps = static_cast<int16_t>(_tx_pwr_offset_steps.load());
  s.offset_qdb = static_cast<int16_t>(s.offset_steps * 2);
  s.saturated_low = _hal.txpwr_saturated_low();
  s.saturated_high = _hal.txpwr_saturated_high();
  /* The Jaguar2 TXAGC block (0x1d00/0x1d80) is write-only — reads return 0
   * (hardware-verified on 8822BU + 8821CU) — so the representative indices
   * come from the HAL's software shadow of the last apply, like the 8814A. */
  int cck = -1, ofdm = -1, mcs7 = -1;
  _hal.txagc_shadow(cck, ofdm, mcs7);
  s.cck_index = static_cast<int16_t>(cck);
  s.ofdm_index = static_cast<int16_t>(ofdm);
  s.mcs7_index = static_cast<int16_t>(mcs7);
  s.hw_readback = false;
  s.rate_diffs_custom = _rate_diffs_on.load();
  return s;
}

void RtlJaguar2Device::SetTxPacketPowerStep(uint8_t step) {
  _tx_pkt_pwr_step = step & 0x7;
  _logger->info("Jaguar2: per-packet TXPWR_OFSET default step = {} "
                "(0=none 1=-3 2=-7 3=-11 4=+3 5=+6 dB)",
                step & 0x7);
}

devourer::TxCaps RtlJaguar2Device::GetTxCaps() {
  /* 8821C is 1T1R (no STBC); 8822B is 2T2R. */
  const uint8_t chains = _variant == jaguar2::ChipVariant::C8821C ? 1 : 2;
  return devourer::tx_caps_for_chains(chains);
}

devourer::AdapterCaps RtlJaguar2Device::GetAdapterCaps() {
  devourer::AdapterCaps c;
  c.supported = true;
  c.generation = devourer::ChipGeneration::Jaguar2;
  c.transport = _device.is_usb() ? "usb" : "pcie";
  c.tx = GetTxCaps();
  c.txpwr = GetTxPowerCaps();
  const uint8_t chains = _variant == jaguar2::ChipVariant::C8821C ? 1 : 2;
  c.tx_chains = chains;
  c.rx_chains = chains;
  c.per_chain_rssi = chains >= 2;
  /* CCX CLM via NhmReader's 11AC map; separated arm-vs-quiet on air (#431). */
  c.busy_airtime_ok = true;
  c.busy_airtime_measured = true;
  c.rx_energy_ok = true;
  c.bw_mask = devourer::bw_mask_for_generation(c.generation);
  /* 5/10 MHz baseband re-clock via the 0x8ac small-BW/clock word — both
   * variants, hardware-validated at both widths, both directions and both
   * bands cross-generation against Jaguar3. The 8822B additionally needs the
   * RF18 re-latch edge after the re-clock (see the set_channel_bw narrowband
   * branch). */
  c.narrowband_ok = true;
  /* Hardware ARQ (truth table at the AdapterCaps declarations): the 8822B
   * die is measured on both counts; the 8821C shares the recipe but has no
   * bench cell yet, so its flags stay false-as-unmeasured. */
  c.ack_responder_ok = _variant == jaguar2::ChipVariant::C8822B;
  c.rx_mac_filters_ok = true;
  c.tx_ac_lifetime_ok = c.tx_be_fast_retry_ok = ac_queue_ok();
  c.tx_retry_limit_ok = _variant == jaguar2::ChipVariant::C8822B;
  /* station_mode_ok: the 8822B die only - both halves measured on one
   * RTL8812BU by tests/realtek_station_onair.sh (numbers and limits at the
   * AdapterCaps declaration). The 8821C runs the same code with no cell. */
  c.station_mode_ok = _variant == jaguar2::ChipVariant::C8822B;
  c.hw_rx_timestamp = true;  /* FrameParserJaguar2 fills RxAtrib.tsfl */
  c.hw_beacon_txtsf = true;  /* StartBeacon: MAC inserts the egress TSF into beacons */
  /* Measured on the 8822B die only (an 8812BU: injected 0x50/0x80 stamped,
   * 34 µs spread); the 8821C runs the same code with no cell. */
  c.hw_injected_mgmt_txtsf = _variant == jaguar2::ChipVariant::C8822B;
  c.tsf_write_ok = true;     /* WriteTsf: REG_TSFTR (8822B readback) */
  c.xtal_cap_max = 0x3f; /* 6-bit AFE crystal-cap trim (0x24/0x28) */
  c.xtal_cap_default = _hal.efuse_logical_byte(0xB9) == 0xFF
                           ? 0x20
                           : (_hal.efuse_logical_byte(0xB9) & 0x3f);
  c.fastretune_ok = true;
  /* TX descriptor TXPWR_OFSET LUT — on-air-confirmed: the RSSI sweep tracks
   * the vendor 0/-3/-7/-11/+3/+6 dB rungs (tests/txpkt_pwr_ofset_onair.sh). */
  c.per_packet_txpower = true;
  c.per_pkt_txpwr_steps = 6;
  c.per_pkt_txpwr_min_qdb = -44; /* -11 dB LUT floor */
  c.per_pkt_txpwr_max_qdb = 24;  /* +6 dB LUT top */
  c.per_pkt_txpwr_measured = true;
  /* LDPC RX: both variants decode HT+VHT LDPC (bench: encoding-matrix
   * devourer↔devourer cells at full delivery, 8822BU cross-checked reporting
   * ldpc=1) and report it per-frame from PHY-status byte7[5]
   * (parse_phy_sts_jgr2). */
  c.ldpc_rx_ht = true;
  c.ldpc_rx_vht = true;
  c.ldpc_rx_flag = true;
  devourer::set_standard_freq_ranges(c);

  if (_variant == jaguar2::ChipVariant::C8821C) {
    c.chip_name = "RTL8821C";
    c.marketing_names = c.transport[0] == 'p' ? "RTL8821CE"
                                              : "RTL8811CU/RTL8821CU";
    c.chip_id = 0x09;
    c.variant = "C8821C";
  } else {
    c.chip_name = "RTL8822B";
    c.marketing_names = c.transport[0] == 'p' ? "RTL8822BE"
                                              : "RTL8822BU/RTL8812BU";
    c.chip_id = 0x0a;
    c.variant = "C8822B";
    /* 8822BU on air: VHT 1SS MCS0 and 2SS MCS0 on 2.4 GHz, every sampled frame
     * decoded as the commanded VHT rate by an 8814AU peer. It is also the die
     * whose TXAGC walk gives 2.4G VHT a real regulatory bound rather than the
     * table's missing-row fallthrough (HalJaguar2::apply_tx_power). The 8821C
     * above is unmeasured. */
    c.vht_2g4_ok = true;
  }
  return c;
}

devourer::EfuseStability RtlJaguar2Device::ProbeEfuseStability(int reads) {
  if (!_brought_up)
    return {}; /* supported=false — the efuse read needs a powered chip */
  constexpr uint16_t kMapLen = 0x200;
  auto st = devourer::ProbeEfuseStabilityImpl(
      [this](uint8_t *buf) {
        _hal.read_efuse_logical_map(buf, kMapLen, /*dump=*/false);
        return true;
      },
      kMapLen, reads);
  _logger->info(
      "efuse-stability: reads={} mismatched={} invalid_id={} id=0x{:04x}",
      st.reads, st.mismatched_reads, st.invalid_id_reads, st.eeprom_id);
  return st;
}

devourer::LaResult RtlJaguar2Device::la_capture(const devourer::LaParams &p) {
  if (!_la) {
    devourer::LaRegs regs = (_variant == jaguar2::ChipVariant::C8821C)
                                ? devourer::la_regs_8821c()
                                : devourer::la_regs_8822b();
    if (_variant == jaguar2::ChipVariant::C8821C &&
        _hal.chip_version().cut == 0) {
      /* Vendor phydm_la_clk_en skips the LA clock on 8821C cut A; without
       * it the engine may never complete — expect a poll timeout. */
      regs.needs_la_clk = false;
      _logger->warn("la_capture: 8821C cut A — LA clock bit unavailable, "
                    "capture may time out");
    }
    _la = std::make_unique<devourer::LaCapture>(_device, _logger, regs);
  }
  /* Serialize against the calibration/thermal register windows. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  return _la->run(p);
}

devourer::ThermalStatus RtlJaguar2Device::GetThermalStatus() {
  devourer::ThermalStatus t;
  if (!_brought_up)
    return t; /* RF reads need a powered chip */
  /* Serialize the RF-window read against the thermal-track tick. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  uint8_t raw = 0, baseline = 0xFF;
  _hal.read_thermal(raw, baseline);
  t.raw = raw;
  t.baseline = baseline;
  t.valid = baseline != 0xFF;
  t.delta = t.valid ? static_cast<int>(raw) - static_cast<int>(baseline) : 0;
  return t;
}

/* The AC-queue knobs are measured on the RTL8822B with three bulk-OUT
 * endpoints only; the 8821C shares this code but not a measurement. */
bool RtlJaguar2Device::ac_queue_ok() const {
  return _variant == jaguar2::ChipVariant::C8822B &&
         _device.bulk_out_ep_count() == 3;
}

/* DEVOURER_TX_BE_FAST_RETRY / _AC_LIFETIME_US, from bring_up, so both Init
 * and InitWrite program them: data_on_be routes DATA to BE after either.
 * After MAC init, before a configured A-MPDU mode and the debug replay. */
void RtlJaguar2Device::apply_ac_tx_queue_knobs() {
  if (!devourer::ac_tx_queue_requested(_cfg.tx))
    return;
  if (!ac_queue_ok()) {
    _logger->warn("Jaguar2: tx.data_on_be / be_fast_retry / ac_lifetime_us "
                  "not applied: measured on the RTL8822B with three "
                  "bulk-OUT endpoints only");
    return;
  }
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (!devourer::apply_ac_tx_queue(_device, _cfg.tx))
    throw std::runtime_error("Jaguar2: AC-queue options could not be set");
}

/* Bulk-OUT endpoint for a built TXDMA block. Every frame leaves on the
 * first endpoint, as it always has, unless DEVOURER_TX_DATA_BE is set: then
 * the block follows its descriptor QSEL through the 3-bulk-OUT TXDMA_PQ_MAP
 * init_trx_cfg writes (BE/BK -> LOW, VI/VO -> NORMAL, the rest -> HIGH), as
 * Jaguar3 routes, so queue and endpoint agree. */
uint8_t RtlJaguar2Device::tx_ep_for(const uint8_t *txdesc) const {
  if (!_cfg.tx.data_on_be || !ac_queue_ok())
    return _device.first_bulk_out_ep();
  switch (txdesc[0x05] & 0x1f) { /* QSEL: dword1 [12:8], SET_TX_DESC_QSEL_8822B */
  case 0: case 1: case 2: case 3:
    return _device.nth_bulk_out_ep(2);
  case 4: case 5: case 6: case 7:
    return _device.nth_bulk_out_ep(1);
  default:
    return _device.first_bulk_out_ep();
  }
}

bool RtlJaguar2Device::send_packet(const uint8_t *packet, size_t length) {
  /* Build one TXDMA block (48-byte descriptor + frame, build_tx_block) and
   * synchronously bulk-OUT. The TX antenna paths are enabled during bring_up,
   * so frames go on-air at the tuned channel. */
  const uint16_t rlen = devourer::radiotap_hdr_len(packet, length);
  if (rlen == 0)
    return false;
  /* A transfer of an exact bulk-MPS multiple never airs on this sync path
   * (no ZLP): pad 8 bytes behind the descriptor then (TxAggPlan.h). */
  const size_t frame_len = length - rlen;
  const uint8_t pkt_offset =
      _device.is_usb()
          ? devourer::single_block_pkt_offset(
                jaguar2::TXDESC_SIZE_8822B, frame_len, devourer::usb_bulk_mps(_device.speed()))
          : 0;
  std::vector<uint8_t> usb_frame(
      jaguar2::TXDESC_SIZE_8822B + static_cast<size_t>(pkt_offset) * 8 + frame_len, 0);
  if (build_tx_block(packet, length, usb_frame.data(), pkt_offset) == 0)
    return false;
  int rc = _device.bulk_send_data_sync_ep(tx_ep_for(usb_frame.data()),
                                     usb_frame.data(), usb_frame.size(),
                                     /*timeout_ms=*/20);
  /* bulk_send_sync_ep returns BYTES SUBMITTED, so `rc >= 0` would also cover
   * a short write — a frame the chip got only a prefix of must not be
   * reported as sent. No error log on the failure path: until the TX-enable
   * registers are programmed the chip NAKs every frame and the caller backs
   * off, so logging here would flood exactly then. */
  return rc == static_cast<int>(usb_frame.size());
}

size_t RtlJaguar2Device::send_packets(const TxPacketView *pkts, size_t count) {
  /* USB TX aggregation (DEVOURER_TX_USB_AGG): pack consecutive frames into
   * shared bulk-OUT URBs — each frame keeps its own 48-byte descriptor, blocks
   * start 8-byte aligned, the FIRST descriptor carries the block count
   * (DMA_TXAGG_NUM). Packing rules in src/TxAggPlan.h. Knob off / PCIe -> the
   * interface-default per-frame loop. */
  const unsigned agg = _cfg.tx.usb_agg_max;
  if (agg <= 1 || !_device.is_usb() || count == 0)
    return IRadio::send_packets(pkts, count);

  devourer::TxAggLimits lim;
  lim.desc_size = jaguar2::TXDESC_SIZE_8822B;
  lim.bulk_size = devourer::usb_bulk_mps(_device.speed());
  /* HalMAC chips parse at most 3 descriptors per bulk transfer (rtw88
   * usb_tx_agg_desc_num / halmac BLK_DESC_NUM) — beyond that the TXDMA
   * misparses (bench-proven on the 8822BU: block 1 re-aired agg-num times).
   * Layout is rtw88-parity: no first-block PKT_OFFSET reserve. */
  lim.max_frames = std::min<unsigned>(agg, 3u);
  lim.descs_per_bulk = 0;
  lim.first_reserve = false;

  size_t done = 0, ok = 0;
  while (done < count) {
    /* Collect the contiguous run for ONE URB: well-formed frames staying on
     * one channel. A frame whose radiotap CHANNEL differs ends the run — the
     * pending URB airs on the old channel, and the retune happens inside
     * build_tx_block when that frame leads the next URB. */
    std::vector<size_t> lens;
    int run_chan = 0; /* 0 = no per-packet CHANNEL seen yet (current channel) */
    bool run_data = false;
    for (size_t i = done; i < count && lens.size() < lim.max_frames; ++i) {
      const uint16_t rlen =
          devourer::radiotap_hdr_len(pkts[i].data, pkts[i].len);
      if (rlen == 0) {
        if (lens.empty())
          ++done; /* skip a malformed leading frame (contract: skipped) */
        break;
      }
      /* DEVOURER_TX_DATA_BE: DATA and the rest leave on different endpoints
       * and one URB goes to one — a change of frame type ends the run. */
      if (_cfg.tx.data_on_be && ac_queue_ok()) {
        const bool data =
            pkts[i].len > rlen && devourer::dot11_is_data(pkts[i].data[rlen]);
        if (lens.empty())
          run_data = data;
        else if (data != run_data)
          break;
      }
      const int want =
          devourer::radiotap_peek_channel(pkts[i].data, pkts[i].len);
      if (lens.empty())
        run_chan = want;
      else if (want > 0 &&
               want != (run_chan > 0 ? run_chan : _channel.Channel))
        break;
      lens.push_back(pkts[i].len - rlen);
    }
    if (lens.empty())
      continue;

    const devourer::TxAggPlan plan =
        devourer::plan_tx_agg(lens.data(), lens.size(), lim);
    if (plan.frames() <= 1) {
      /* One block (or a frame the URB cap refuses): the classic single-frame
       * path is byte-identical and uncapped. */
      if (send_packet(pkts[done].data, pkts[done].len))
        ++ok;
      ++done;
      continue;
    }

    std::vector<uint8_t> urb(plan.total, 0);
    size_t built = 0;
    for (size_t k = 0; k < plan.frames(); ++k) {
      const uint8_t poff = (k == 0 && plan.shim) ? 1 : 0;
      if (build_tx_block(pkts[done + k].data, pkts[done + k].len,
                         urb.data() + plan.blocks[k].offset, poff) == 0)
        break; /* pre-validated, so only a defensive bail */
      ++built;
    }
    if (built != plan.frames()) {
      for (size_t k = 0; k < plan.frames(); ++k, ++done)
        if (send_packet(pkts[done].data, pkts[done].len))
          ++ok;
      continue;
    }

    /* First descriptor advertises the block count. Dword7 sits inside the
     * checksummed 32 bytes, so re-checksum (idempotent — the checksum field
     * is re-zeroed first). */
    uint8_t *first = urb.data() + plan.blocks[0].offset;
    SET_TX_DESC_DMA_TXAGG_NUM_8822B(first, plan.frames());
    jaguar2::cal_txdesc_chksum_8822b(first);

    const int rc = _device.bulk_send_data_sync_ep(tx_ep_for(first),
                                             urb.data(), urb.size(),
                                             /*timeout_ms=*/50);
    /* Full write or nothing submitted: a truncated URB means the chip got a
     * prefix — some trailing block partial or absent — and there is no way to
     * say which frames aired, so none may be counted. A genuine short write
     * (rc >= 0) is rare and actionable, so it is logged; rc < 0 stays quiet
     * like the single-frame path (NAK-backoff flood). */
    const bool sent_all = rc == static_cast<int>(urb.size());
    if (rc >= 0 && !sent_all)
      _logger->error("8822B aggregated TX short on EP 0x{:02x}: {}/{} "
                     "({} frames dropped)",
                     tx_ep_for(first), rc, urb.size(), plan.frames());
    devourer::Ev(_logger->events(), "tx.agg")
        .f("frames", (unsigned long long)plan.frames())
        .f("bytes", (unsigned long long)urb.size())
        .f("sent", (long long)rc)
        .f("shim", plan.shim)
        .f("ok", sent_all);
    if (sent_all)
      ok += plan.frames();
    done += plan.frames();
  }
  return ok;
}

size_t RtlJaguar2Device::build_tx_block(const uint8_t *packet, size_t length,
                                        uint8_t *out, uint8_t pkt_offset) {
  /* Parse the radiotap header for rate/bw/coding and fill the 8822B TX
   * descriptor + 802.11 frame at `out` (contract in the header decl).
   * Ported from RtlJaguar3Device::send_packet (shared halmac 88xx descriptor). */
  if (length < sizeof(struct ieee80211_radiotap_header))
    return 0;
  uint16_t radiotap_length = get_unaligned_le16(packet + 2);
  if (radiotap_length == 0 || static_cast<size_t>(radiotap_length) >= length)
    return 0;
  const size_t frame_len = length - radiotap_length;

  uint8_t fixed_rate = MGN_1M;
  uint8_t sgi = 0, ldpc = 0, stbc = 0;
  ChannelWidth_t bwidth = CHANNEL_WIDTH_20;
  bool vht = (radiotap_length != 0x0d);
  bool rate_from_radiotap = false;
  /* Per-packet hop target from a radiotap CHANNEL field (0 = none present). */
  int radiotap_channel = 0;
  /* Per-packet TX-power delta (dB) from a radiotap DBM_TX_POWER field; on an
   * INJECTED frame we treat it as a delta to the rate's calibrated power and
   * quantize to the descriptor TXPWR_OFSET LUT (the vendor skips this field, so
   * there is no absolute-dBm convention to violate). INT_MIN = not present. */
  int radiotap_pkt_pwr_db = INT_MIN;

  auto *rtap_hdr = reinterpret_cast<struct ieee80211_radiotap_header *>(
      const_cast<uint8_t *>(packet));
  struct ieee80211_radiotap_iterator it;
  int ret = ieee80211_radiotap_iterator_init(&it, rtap_hdr, radiotap_length,
                                             nullptr);
  while (!ret) {
    ret = ieee80211_radiotap_iterator_next(&it);
    if (ret)
      continue;
    switch (it.this_arg_index) {
    case IEEE80211_RADIOTAP_RATE:
      fixed_rate = *it.this_arg;
      rate_from_radiotap = true;
      break;
    case IEEE80211_RADIOTAP_CHANNEL:
      /* 2 x __le16: frequency (MHz), then flags. Frequency is authoritative
       * for the per-packet hop target; flags are ignored (rate/BW come from
       * the RATE/MCS/VHT fields). Same contract as the Jaguar1/Jaguar3 paths. */
      radiotap_channel =
          devourer::freq_to_chan(get_unaligned_le16(it.this_arg));
      break;
    case IEEE80211_RADIOTAP_DBM_TX_POWER:
      /* Signed 1-byte dB — the per-packet power delta (see the field decl). */
      radiotap_pkt_pwr_db = static_cast<int8_t>(*it.this_arg);
      break;
    case IEEE80211_RADIOTAP_MCS: {
      const devourer::RadiotapMcsField m =
          devourer::decode_radiotap_mcs_field(it.this_arg);
      if (m.bw40)
        bwidth = CHANNEL_WIDTH_40;
      sgi = m.sgi;
      ldpc = m.ldpc;
      stbc = m.stbc;
      if (m.have_mcs) {
        fixed_rate = MGN_MCS0 + m.mcs;
        rate_from_radiotap = true;
      }
    } break;
    case IEEE80211_RADIOTAP_VHT: {
      uint8_t known = it.this_arg[0];
      uint8_t flags = it.this_arg[2];
      if ((known & 4) && (flags & 4))
        sgi = 1;
      if ((known & 1) && (flags & 1))
        stbc = 1;
      if (known & 0x40) {
        auto b = it.this_arg[3] & 0x1f;
        if (b >= 1 && b <= 3)
          bwidth = CHANNEL_WIDTH_40;
        else if (b >= 4 && b <= 10)
          bwidth = CHANNEL_WIDTH_80;
      }
      if (it.this_arg[8] & 1)
        ldpc = 1;
      unsigned mcs = (it.this_arg[4] >> 4) & 0x0f;
      unsigned nss = it.this_arg[4] & 0x0f;
      if (nss > 0) {
        if (nss > 4)
          nss = 4;
        if (mcs > 9)
          mcs = 9;
        fixed_rate = MGN_VHT1SS_MCS0 + ((nss - 1) * 10 + mcs);
        rate_from_radiotap = true;
      }
    } break;
    default:
      break;
    }
  }

  /* Radiotap CHANNEL is authoritative for per-packet frequency, exactly as
   * RATE/MCS are for rate: a frame asking for a different channel triggers a
   * lean FastRetune before the descriptor is built (same contract as the
   * Jaguar1/Jaguar3 paths). */
  if (radiotap_channel > 0 && radiotap_channel != _channel.Channel)
    FastRetune(static_cast<uint8_t>(radiotap_channel), /*cache_rf=*/true);

  /* Rate-less frame -> apply the SetTxMode default; per-packet radiotap wins. */
  if (!rate_from_radiotap && _tx_mode_default.has_value()) {
    const devourer::TxParams tp = devourer::tx_mode_to_params(*_tx_mode_default);
    fixed_rate = tp.fixed_rate;
    vht = tp.vht;
    sgi = tp.sgi ? 1 : 0;
    ldpc = tp.ldpc ? 1 : 0;
    stbc = tp.stbc ? 1 : 0;
    bwidth = static_cast<ChannelWidth_t>(tp.bwidth);
  }

  uint8_t bw_desc = (bwidth == CHANNEL_WIDTH_40)   ? 1
                    : (bwidth == CHANNEL_WIDTH_80) ? 2
                                                   : 0;
  /* RA group by rate family/NSS/band (rateid_for_mgn, RateDefinitions.h):
   * the group is the rate-space the fw retry ladder walks — the inherited
   * `vht ? 9 : 8` put HT frames in VHT_2SS, whose retries wander into VHT
   * rates on this fw (witness-measured, tests/retry_ladder_probe.sh). */
  uint8_t rate_id = rateid_for_mgn(static_cast<unsigned char>(fixed_rate),
                                   _channel.Channel > 14);

  /* Sub-channel (rtl8821c_sc_mapping): when the frame BW is narrower than the
   * tuned channel BW, tell the PHY which 20/40 MHz slice it occupies so the
   * frame lands on the primary rather than the block centre. Same-BW -> 0
   * (DONT_CARE), byte-identical to the prior behaviour. _channel.ChannelOffset
   * is the primary_ch_idx (40 MHz: 1=lower/2=upper; 80 MHz: 1..4 lowest..
   * highest, per off80 = +6/+2/-2/-6). VHT_DATA_SC_* codes from rtw_rf.h. */
  uint8_t data_sc = 0;
  {
    const uint8_t pidx = _channel.ChannelOffset;
    if (_channel.ChannelWidth == CHANNEL_WIDTH_80) {
      if (bwidth == CHANNEL_WIDTH_40)
        data_sc = (pidx <= 2) ? 10 : 9; /* 40 LOWER / UPPER of 80 */
      else if (bwidth == CHANNEL_WIDTH_20)
        data_sc = (pidx == 1)   ? 4      /* 20 LOWEST  */
                  : (pidx == 2) ? 2      /* 20 LOWER   */
                  : (pidx == 3) ? 1      /* 20 UPPER   */
                  : (pidx == 4) ? 3      /* 20 UPPERST */
                                : 0;
    } else if (_channel.ChannelWidth == CHANNEL_WIDTH_40 &&
               bwidth == CHANNEL_WIDTH_20) {
      data_sc = (pidx == 2) ? 1 : (pidx == 1) ? 2 : 0; /* 20 UPPER/LOWER of 40 */
    }
  }

  /* Drop STBC on the 1T1R variant (8821C) — STBC needs >=2 TX chains, so an
   * STBC-marked frame there is malformed and never decodes. Warn once. */
  if (stbc && !GetTxCaps().stbc_ok) {
    static bool warned = false;
    if (!warned) {
      _logger->warn("STBC requested on a 1T1R chip (8821C) — dropping the STBC "
                    "flag to keep frames decodable");
      warned = true;
    }
    stbc = 0;
  }

  const uint8_t *dot11 = packet + radiotap_length;
  bool bmc = frame_len >= 6 && (dot11[4] & 0x01);

  /* 802.11 header length for the descriptor WHEADER_LEN field: base 24 B, +2
   * for QoS data, +6 for 4-address (ToDS+FromDS). */
  uint8_t hdrlen = 24;
  if (frame_len >= 2) {
    uint8_t fc0 = dot11[0], fc1 = dot11[1];
    if ((fc0 & 0x0c) == 0x08 && (fc0 & 0x80))
      hdrlen += 2; /* QoS data */
    if ((fc1 & 0x03) == 0x03)
      hdrlen += 6; /* 4-address */
  }

  /* DEVOURER_TX_NDPA=1 — beamforming self-sounding: mark injected frames as
   * NDPA so the armed sounding engine (DEVOURER_BF_ARM_SOUNDER, InitWrite)
   * follows each with a hardware-generated NDP. Same knob as Jaguar-1/-3. */
  const bool ndpa = _cfg.bf.ndpa_period > 0;
  /* Per-packet TX power: a radiotap DBM_TX_POWER on this frame (quantized to
   * the descriptor LUT) wins per-packet; otherwise the SetTxPacketPowerStep
   * default. Zero cost — a descriptor bitfield, no register write. */
  const uint8_t pkt_pwr_step =
      radiotap_pkt_pwr_db != INT_MIN
          ? jaguar2::txpkt_pwr_step_for_db(radiotap_pkt_pwr_db)
          : _tx_pkt_pwr_step.load();
  jaguar2::fill_data_tx_desc_8822b(
      out, static_cast<uint16_t>(frame_len), MRateToHwRate(fixed_rate), rate_id,
      bw_desc, sgi != 0, ldpc != 0, stbc, bmc,
      static_cast<uint8_t>(hdrlen >> 1), ndpa, data_sc, pkt_pwr_step,
      pkt_offset);
  if (_cfg.tx.report) {
    /* DEVOURER_TX_REPORT: SPE_RPT asks the fw for a CCX TX report; the
     * report echoes SW_DEFINE's low byte, so stamp a rotating tag for
     * per-frame correlation (src/TxReport.h). The tag goes on EVERY frame
     * while the request samples every Nth (cfg value = N): the fw's CCX
     * emission saturates at ~1.3k reports/s, and with the tag continuous a
     * received-report tag delta other than N is a dropped report. Both
     * fields sit inside the checksummed span — re-checksum (idempotent). */
    const uint64_t k = _tx_rpt_tag.fetch_add(1);
    SET_TX_DESC_SPE_RPT_8822B(
        out, k % static_cast<uint64_t>(_cfg.tx.report) == 0 ? 1 : 0);
    SET_TX_DESC_SW_DEFINE_8822B(out, static_cast<uint16_t>(k & 0xff));
    jaguar2::cal_txdesc_chksum_8822b(out);
  }
  /* Per-frame retry limit from cfg (DEVOURER_TX_RETRY_LIMIT, default 0) —
   * the fill_data_tx_desc builder hardcodes 12, which floods a busy
   * half-duplex link. Both fields sit inside the checksummed span. */
  SET_TX_DESC_RTY_LMT_EN_8822B(out, 1);
  SET_TX_DESC_RTS_DATA_RTY_LMT_8822B(out, _cfg.tx.retry_limit);
  /* RA-group override (DEVOURER_TX_RATEID): the ladder-sweep lever the
   * retry-ladder probe drives (tests/retry_ladder_probe.sh). Checksummed
   * span. */
  if (_cfg.debug.tx_rateid)
    SET_TX_DESC_RATE_ID_8822B(out, *_cfg.debug.tx_rateid);
  /* Retry rate-fallback control (DEVOURER_TX_RETRY_FALLBACK): default leaves
   * the builder's DISDATAFB=0 (the fw ladder); Off pins retries at the
   * descriptor rate. No floor form (the RetryFallback note in DeviceConfig.h
   * has the measurement). Same checksummed span as the retry limit. */
  if (_cfg.tx.retry_fallback == devourer::RetryFallback::Off)
    SET_TX_DESC_DISDATAFB_8822B(out, 1);
  /* DEVOURER_TX_DATA_BE: DATA frames ride BE (QSEL 0) and tx_ep_for routes
   * the block to that queue's endpoint; a SetAmpduMode TID or
   * DEVOURER_TX_QSEL below wins, and the endpoint follows it. Checksummed
   * span. */
  if (_cfg.tx.data_on_be && ac_queue_ok() && frame_len >= 1 &&
      devourer::dot11_is_data(dot11[0]))
    SET_TX_DESC_QSEL_8822B(out, 0);
  jaguar2::cal_txdesc_chksum_8822b(out);
  const devourer::AmpduMode am = _ampdu; /* one lock-free load */
  if (am.enabled || _cfg.debug.tx_qsel || _cfg.debug.tx_ampdu_max) {
    /* A-MPDU descriptor half. The product SetAmpduMode state applies first
     * (data QSEL + AGG_EN + MAX_AGG_NUM + density + retry), then the raw
     * DEVOURER_TX_QSEL / DEVOURER_TX_AMPDU spike knobs override for
     * register-level experimentation. All inside the checksummed span —
     * re-checksum once at the end. */
    if (am.enabled) {
      SET_TX_DESC_QSEL_8822B(out, am.tid);
      SET_TX_DESC_AGG_EN_8822B(out, 1);
      SET_TX_DESC_MAX_AGG_NUM_8822B(out, am.max_num & 0x1f);
      SET_TX_DESC_AMPDU_DENSITY_8822B(out, am.density & 0x7);
      SET_TX_DESC_RTS_DATA_RTY_LMT_8822B(out, am.no_ack ? 0 : _cfg.tx.retry_limit);
    }
    if (_cfg.debug.tx_qsel)
      SET_TX_DESC_QSEL_8822B(out, *_cfg.debug.tx_qsel);
    if (_cfg.debug.tx_ampdu_max) {
      SET_TX_DESC_AGG_EN_8822B(out, 1);
      SET_TX_DESC_MAX_AGG_NUM_8822B(out, *_cfg.debug.tx_ampdu_max & 0x1f);
      SET_TX_DESC_AMPDU_DENSITY_8822B(out, _cfg.debug.tx_ampdu_density & 0x7);
      if (_cfg.debug.tx_ampdu_rty)
        SET_TX_DESC_RTS_DATA_RTY_LMT_8822B(out, *_cfg.debug.tx_ampdu_rty);
    }
    jaguar2::cal_txdesc_chksum_8822b(out);
  }
  const size_t frame_off =
      jaguar2::TXDESC_SIZE_8822B + static_cast<size_t>(pkt_offset) * 8;
  std::memcpy(out + frame_off, dot11, frame_len);
  return frame_off + frame_len;
}

SelectedChannel RtlJaguar2Device::GetSelectedChannel() { return _channel; }

bool RtlJaguar2Device::GetPermanentMacAddress(uint8_t out[6]) {
  /* Under _reg_mu like every register-touching entry point: a pre-init call
   * triggers the HAL's lazy logical-map walk, which is real register I/O. Any
   * of those control-INs can throw on a USB glitch (rtw_read's
   * std::ios_base::failure) — the contract folds that into false ("no stable
   * identity available"), it must not escape from an accessor. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  try {
    return _hal.perm_mac(out);
  } catch (const std::exception &e) {
    _logger->warn("GetPermanentMacAddress: efuse walk failed ({})", e.what());
    return false;
  }
}

bool RtlJaguar2Device::StartBeacon(const uint8_t *beacon, size_t len,
                                   int interval_tu) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_station.armed()) {
    _logger->error("beacon-tbtt(J2): refused: a station identity owns port 0 "
                   "(ClearStationIdentity first)");
    return false;
  }
  /* Mirrors the working Jaguar3 path (RtlJaguar3Device::StartBeacon) — the same
   * two bugs (beacon at page 0, radiotap-in-rsvd-page) applied here. Validated on
   * hardware: RTL8812BU (2357:012d, Jaguar2) auto-transmits the beacon at TBTT,
   * decoded by an 8822E RX (~100 beacons / 12 s). */
  size_t rt = (len >= 4) ? (size_t)(beacon[2] | (beacon[3] << 8)) : 0;
  if (rt > len) rt = 0;
  const uint8_t *mpdu = beacon + rt;
  size_t mpdu_len = len - rt;
  /* Download to the real reserved-page boundary (send_fw_page beacon descriptor:
   * QSEL_BEACON + BMC/HWSEQ/DISQSELSEQ + bcn-valid latch). */
  if (!_fw.download_rsvd_page(_fw.rsvd_boundary(), mpdu,
                              static_cast<uint32_t>(mpdu_len))) {
    _logger->error("beacon(J2): rsvd-page beacon download failed");
    return false;
  }
  /* Port identity: MAC (REG_MACID 0x0610) + BSSID (REG_BSSID 0x0618) from the
   * MPDU's addr2/addr3 (rtw_vif_port_config). */
  if (mpdu_len >= 24) {
    const uint8_t *sa = mpdu + 10, *bs = mpdu + 16;
    _device.rtw_write<uint32_t>(0x0610, (uint32_t)sa[0] | (sa[1] << 8) |
                                            (sa[2] << 16) | ((uint32_t)sa[3] << 24));
    _device.rtw_write16(0x0614, (uint16_t)(sa[4] | (sa[5] << 8)));
    _device.rtw_write<uint32_t>(0x0618, (uint32_t)bs[0] | (bs[1] << 8) |
                                            (bs[2] << 16) | ((uint32_t)bs[3] << 24));
    _device.rtw_write16(0x061c, (uint16_t)(bs[4] | (bs[5] << 8)));
  }
  /* net_type = AP (REG_CR+2 0x0102 [1:0]); interval; BCN_CTRL = EN_BCN_FUNCTION |
   * DIS_TSF_UDT (0x18); EN_BCNQ_DL (BIT22 REG_FWHW_TXQ_CTRL).
   *
   * ROLLBACK: from the first enabling write on, a failure must not leave a
   * half-armed beacon behind - the chip beacons autonomously, and Jaguar2 has
   * no teardown power-down to silence it. The touch is recorded BEFORE that
   * write; a refused write (false) rolls back and returns false, a throw
   * rolls back and rethrows (rollback_beacon_arm_locked), and StopBeacon also
   * disarms a touched-but-never-armed beacon. The && chain stops at the first
   * refusal; on success it writes the same registers in the same order. */
  _bcn_hw_touched = true;
  bool armed = false;
  try {
    uint8_t nt = _device.rtw_read8(0x0102);
    armed =
        _device.rtw_write8(0x0102, static_cast<uint8_t>((nt & ~0x03u) | 0x03u)) &&
        _device.rtw_write16(0x0554 /* REG_BCN_INTERVAL */,
                            static_cast<uint16_t>(interval_tu)) &&
        _device.rtw_write8(0x0550 /* REG_BCN_CTRL */, (1u << 3) | (1u << 4));
    if (armed) {
      uint32_t txq = _device.rtw_read<uint32_t>(0x0420 /* REG_FWHW_TXQ_CTRL */);
      armed = _device.rtw_write<uint32_t>(0x0420,
                                          txq | (1u << 22) /* BIT_EN_BCNQ_DL */);
    }
  } catch (...) {
    rollback_beacon_arm_locked("a register access threw");
    throw;
  }
  if (!armed) {
    rollback_beacon_arm_locked("a register write was refused");
    return false;
  }
  /* Retain the MPDU + interval for the TBTT-steer re-download
   * (AdjustBeaconTiming*): the J2 engine loses the bcn-valid latch on any
   * re-latch and the hardware does not keep the reserved-page bytes. */
  _bcn_mpdu.assign(mpdu, mpdu + mpdu_len);
  _bcn_interval_tu = interval_tu > 0 ? interval_tu : 100;
  _tbtt_off_us = 0;  // fresh beacon function: TBTT grid at TSF % period == 0
  _logger->info("beacon(J2): beacon@rsvd_boundary, net_type->AP, BCN_CTRL=0x18, "
                "EN_BCNQ_DL (interval {} TU)", interval_tu);
  return true;
}

/* Re-download the retained reserved-page beacon to re-arm the bcn-valid latch.
 * The J2 beacon engine loses the latch on ANY TBTT re-latch (bench-proven on
 * the 8812BU: the beacon stops airing after both the one-shot interval tweak
 * and the EN_BCN_FUNCTION toggle), and the hardware does not keep the
 * reserved-page bytes — but the driver does (StartBeacon). So every steer is
 * "re-latch, then re-download": the TBTT re-derives from the steered timebase
 * and the fresh download re-asserts the valid latch (its poll is the success
 * signal). Costs one skipped beacon per correction. Caller holds _reg_mu. */
bool RtlJaguar2Device::UpdateBeaconPayload(const uint8_t *beacon, size_t len) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_bcn_mpdu.empty()) {
    _logger->error("beacon(J2): UpdateBeaconPayload without an active beacon");
    return false;
  }
  /* Same buffer contract as StartBeacon: strip a leading radiotap header. */
  size_t rt = (len >= 4) ? (size_t)(beacon[2] | (beacon[3] << 8)) : 0;
  if (rt > len) rt = 0;
  _bcn_mpdu.assign(beacon + rt, beacon + len);
  /* The steer re-download path, with new content: the fresh rsvd-page store
   * replaces the TBTT engine's buffer and re-arms the valid latch (its poll is
   * the success signal). Interval/TBTT/port identity untouched. */
  return redownload_beacon_locked();
}

uint32_t RtlJaguar2Device::GetTxDmaStatus() {
  /* Serialized on _reg_mu against the other register-touching control
   * calls. A failed transfer still throws. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  return _device.rtw_read<uint32_t>(0x0210); /* REG_TXDMA_STATUS */
}

bool RtlJaguar2Device::ReadPacketBuffer(int sel, uint32_t offset,
                                        uint8_t *out, size_t n) {
  /* halmac read_buf_88xx (the 88xx common code): 4 KiB windows at
   * 0x8000..0x8FFF, TX FIFO based at window 0x780 and the LLT at 0x650,
   * selected through the low 12 bits of REG_PKTBUF_DBG_CTRL (0x0140). */
  uint32_t base;
  if (sel == 0)
    base = 0x780; /* TX FIFO */
  else if (sel == 1)
    base = 0x650; /* LLT */
  else
    return false;
  /* Dword alignment and the window of the LAST byte inside the 12-bit field
   * (src/PktBufWindow.h, pinned by tests/txqueue_selftest.cpp). The size of
   * the selected memory is not bounded here (see the declaration). */
  if (!devourer::pktbuf_read_fits(base, offset, n))
    return false;
  if (n == 0)
    return true;
  if (out == nullptr)
    return false; /* nothing to write into - refused before the window moves */
  /* The whole save/select/read/restore under _reg_mu: the window is shared
   * with every other register user of this backend, la_capture included
   * (which also holds _reg_mu), so a concurrent select cannot move it under
   * this walk. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  uint32_t win = (offset >> 12) + base;
  uint32_t residue = offset & 0xFFF;
  const uint16_t saved = _device.rtw_read16(0x0140);
  /* Restore the borrowed window on every exit, a throwing read included: a
   * read that fails mid-walk must not leave 0x0140 pointing into the TX FIFO
   * for the next user of the window. A destructor must not throw, so a
   * failed restore is logged, not thrown. */
  struct WindowRestore {
    RtlAdapter &dev;
    uint16_t value;
    Logger_t &log;
    ~WindowRestore() {
      bool ok = false;
      try {
        ok = dev.rtw_write16(0x0140, value);
      } catch (...) {
      }
      if (!ok) {
        try {
          log->warn("Jaguar2 ReadPacketBuffer: restoring REG_PKTBUF_DBG_CTRL "
                    "(0x0140 = 0x{:04x}) failed - the debug window is left "
                    "pointing elsewhere", value);
        } catch (...) {
        }
      }
    }
  } restore{_device, saved, _logger};
  const uint16_t hi = static_cast<uint16_t>(saved & 0xF000);
  size_t got = 0;
  while (got < n) {
    /* A window select that did not land would make the reads below return
     * whatever the window last mapped - refuse rather than report it. */
    if (!_device.rtw_write16(0x0140, static_cast<uint16_t>(win | hi)))
      return false;
    for (uint32_t a = 0x8000 + residue; a <= 0x8FFF && got < n; a += 4) {
      const uint32_t v = _device.rtw_read<uint32_t>(static_cast<uint16_t>(a));
      out[got + 0] = static_cast<uint8_t>(v);
      out[got + 1] = static_cast<uint8_t>(v >> 8);
      out[got + 2] = static_cast<uint8_t>(v >> 16);
      out[got + 3] = static_cast<uint8_t>(v >> 24);
      got += 4;
    }
    residue = 0;
    win++;
  }
  return true;
}

/* The StartBeacon enables, reversed: EN_BCN_FUNCTION off (keep DIS_TSF_UDT),
 * beacon-queue download off, net_type back to No Link. Idempotent. Shared by
 * StopBeacon and StartBeacon's failure rollback. Returns false if any write
 * was refused (every write is still attempted). Caller holds _reg_mu. */
bool RtlJaguar2Device::disable_beacon_locked() {
  bool ok = _device.rtw_write8(0x0550 /* REG_BCN_CTRL */, (1u << 4));
  uint32_t txq = _device.rtw_read<uint32_t>(0x0420 /* REG_FWHW_TXQ_CTRL */);
  ok = _device.rtw_write<uint32_t>(0x0420,
                                   txq & ~(1u << 22) /* BIT_EN_BCNQ_DL */) &&
       ok;
  /* net_type belongs to a station arm while one is held: leave it. */
  if (!_station.armed()) {
    uint8_t nt = _device.rtw_read8(0x0102);
    ok = _device.rtw_write8(0x0102, static_cast<uint8_t>(nt & ~0x03u)) && ok;
  }
  return ok;
}

/* Undo a StartBeacon that failed after its first enabling write (a register
 * write refused, or an access that threw). The beacon is OFF after this - a
 * failed RE-arm included, since the disable also stops the previous beacon -
 * so its active-state record goes too, and every timing/payload call
 * (UpdateBeaconPayload, the TBTT steers, PinBeaconTbtt) refuses as for no
 * beacon. If the disable itself does not land, _bcn_hw_touched stays set and
 * StopBeacon retries it. Never throws. Caller holds _reg_mu. */
void RtlJaguar2Device::rollback_beacon_arm_locked(const char *why) {
  _bcn_mpdu.clear();
  _bcn_interval_tu = 0;
  _tbtt_off_us = 0;
  bool off = false;
  try {
    off = disable_beacon_locked();
  } catch (...) {
  }
  if (off)
    _bcn_hw_touched = false;
  try {
    if (off)
      _logger->error("beacon(J2): StartBeacon failed mid-arm ({}) - rolled back",
                     why);
    else
      _logger->error("beacon(J2): StartBeacon failed mid-arm ({}) and the "
                     "rollback did not land - StopBeacon will retry the "
                     "disable", why);
  } catch (...) {
  }
}

bool RtlJaguar2Device::StopBeacon() {
  std::lock_guard<std::mutex> lk(_reg_mu);
  /* Also when StartBeacon touched the enables but never finished arming
   * (_bcn_hw_touched, see StartBeacon's rollback): disarm that too. */
  if (_bcn_mpdu.empty() && !_bcn_hw_touched)
    return false;
  const bool off = disable_beacon_locked();
  _bcn_mpdu.clear();
  _bcn_interval_tu = 0;
  if (!off) {
    /* A refused disable write: the beacon may still be airing. Keep the
     * touch so a retry runs the disable again, and say so. */
    _bcn_hw_touched = true;
    _logger->error("beacon(J2): StopBeacon - a disable write was refused; "
                   "retry StopBeacon");
    return false;
  }
  _bcn_hw_touched = false;
  _logger->info("beacon(J2): stopped (EN_BCN off, EN_BCNQ_DL off, net_type->NoLink)");
  return true;
}

bool RtlJaguar2Device::redownload_beacon_locked() {
  if (_bcn_mpdu.empty())
    return false;
  if (!_fw.download_rsvd_page(_fw.rsvd_boundary(), _bcn_mpdu.data(),
                              static_cast<uint32_t>(_bcn_mpdu.size()))) {
    _logger->error("beacon(J2): TBTT-steer rsvd-page re-download failed — "
                   "beacon may have stopped airing");
    return false;
  }
  return true;
}

int32_t RtlJaguar2Device::AdjustBeaconTiming(int32_t microseconds) {
  int nominal;
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    nominal = _bcn_interval_tu;
  }
  if (nominal <= 0) return 0;  // no active beacon
  /* Round to whole TU (REG_BCN_INTERVAL is integer TU); sign follows the request
   * (>0 = later/retard => longer one-shot interval, <0 = earlier/advance). */
  int delta_tu = (microseconds >= 0 ? microseconds + 512 : microseconds - 512) / 1024;
  if (delta_tu == 0) return 0;  // below 1-TU resolution
  int one = nominal + delta_tu;
  if (one < 1) {  // can't shorten below one TU
    one = 1;
    delta_tu = one - nominal;
  }
  /* Latch one interval at the tweaked length; after exactly one TBTT fires
   * under it the phase has advanced/retarded by delta_tu TU, then restore
   * nominal (the J3 mechanism). On J2 the tweak drops the bcn-valid latch, so
   * follow the restore with the reserved-page re-download.
   *
   * The interval register latches at a TBTT, so the shift count = the number
   * of TBTTs between the tweak-latch and the restore-latch — a fixed sleep
   * races with the beacon phase (bench-caught on the 8821CE: an advance whose
   * write+restore land inside one period is a silent no-op; one held past two
   * shortened periods double-shifts). Phase-align off the TSF instead (TBTT
   * fires at TSF % interval == 0): read the in-period position, write the
   * tweak, then time the restore to land mid-way into the FIRST tweaked
   * interval — the restore latches at that interval's closing TBTT, so exactly
   * one fires under the tweak. Positions are measured against the TBTT grid
   * (TSF % period == _tbtt_off_us — prior coarse steers move the grid off the
   * TSF). Serialize register access on _reg_mu but release it across the
   * waits so the coex/thermal tick isn't starved. */
  const int64_t period_us = static_cast<int64_t>(nominal) * 1024;
  auto grid_pos = [&]() {  // in-period position vs the TBTT grid; under _reg_mu
    uint32_t hi = _device.rtw_read<uint32_t>(0x0564);
    uint32_t lo = _device.rtw_read<uint32_t>(0x0560);
    int64_t p = static_cast<int64_t>(((static_cast<uint64_t>(hi) << 32) | lo) %
                                     static_cast<uint64_t>(period_us));
    return ((p - _tbtt_off_us) % period_us + period_us) % period_us;
  };
  int64_t pos;
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    pos = grid_pos();
  }
  /* Keep the tweak write clear of the next TBTT (so the latching TBTT is
   * unambiguous even against register/sleep jitter). */
  if (pos > period_us - 20000)
    std::this_thread::sleep_for(
        std::chrono::microseconds(period_us - pos + 5000));
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    pos = grid_pos();
    _device.rtw_write16(0x0554 /* REG_BCN_INTERVAL */, static_cast<uint16_t>(one));
  }
  /* latch TBTT in (period - pos) µs; restore mid-first-tweaked-interval. */
  std::this_thread::sleep_for(std::chrono::microseconds(
      (period_us - pos) + static_cast<int64_t>(one) * 512));
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _device.rtw_write16(0x0554, static_cast<uint16_t>(nominal));
    _tbtt_off_us = ((_tbtt_off_us + static_cast<int64_t>(delta_tu) * 1024) %
                        period_us + period_us) % period_us;
    if (!redownload_beacon_locked())
      return 0;
  }
  _logger->info("beacon(J2): TBTT shift {} TU ({} us) via one-shot interval "
                "{}->{}->{} TU + rsvd-page re-download",
                delta_tu, delta_tu * 1024, nominal, one, nominal);
  return delta_tu * 1024;
}

int32_t RtlJaguar2Device::AdjustBeaconTimingFine(int32_t microseconds) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_bcn_interval_tu <= 0) return 0;  // no active beacon
  /* Same mechanism as J3: a bare TSF write with the beacon function running
   * leaves the TBTT latched, so toggle the beacon function off, shift the
   * port-0 TSF, toggle on — the TBTT counter re-derives from the shifted TSF
   * at microsecond resolution (TBTT fires at TSF % interval, so subtracting
   * `microseconds` advances (<0) / retards (>0) the next boundary by that many
   * µs). On J2 the toggle drops the bcn-valid latch, so re-download the
   * reserved-page beacon afterwards to re-arm it. */
  uint32_t hi = _device.rtw_read<uint32_t>(0x0564);
  uint32_t lo = _device.rtw_read<uint32_t>(0x0560);
  uint64_t tsf = (static_cast<uint64_t>(hi) << 32) | lo;
  uint64_t nt = tsf - static_cast<uint64_t>(static_cast<int64_t>(microseconds));
  uint8_t bc = _device.rtw_read8(0x0550 /* REG_BCN_CTRL */);
  _device.rtw_write8(0x0550, static_cast<uint8_t>(bc & ~(1u << 3)));  // clear EN_BCN_FUNCTION
  _device.rtw_write<uint32_t>(0x0560, static_cast<uint32_t>(nt));
  _device.rtw_write<uint32_t>(0x0564, static_cast<uint32_t>(nt >> 32));
  _device.rtw_write8(0x0550, static_cast<uint8_t>(bc | (1u << 3)));   // set EN_BCN_FUNCTION
  _tbtt_off_us = 0;  // the re-latch re-derives the TBTT grid from the TSF
  if (!redownload_beacon_locked())
    return 0;
  _logger->info("beacon(J2): fine TBTT shift {} us (TSF toggle + rsvd-page "
                "re-download)", microseconds);
  return microseconds;
}

int32_t RtlJaguar2Device::PinBeaconTbtt(int32_t offset_us) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  if (_bcn_interval_tu <= 0) return 0;  // no active beacon
  const int64_t period_us = static_cast<int64_t>(_bcn_interval_tu) * 1024;
  const int64_t off =
      ((static_cast<int64_t>(offset_us) % period_us) + period_us) % period_us;
  /* Same shift + re-latch as AdjustBeaconTimingFine — the TBTT re-derives
   * from (TSF - off), i.e. it will fire when TSF % period == off — followed
   * IMMEDIATELY by a TSF restore write: a bare TSF write does not move the
   * TBTT (bench-proven), so the pinned phase survives while the reported TSF
   * returns to its original timeline. The residual discontinuity is one
   * register-write latency (~µs over PCIe MMIO). Keep the off-timeline window
   * minimal: restore before the reserved-page re-download. */
  auto read_tsf = [&]() {
    uint32_t hi = _device.rtw_read<uint32_t>(0x0564);
    uint32_t lo = _device.rtw_read<uint32_t>(0x0560);
    if (_device.rtw_read<uint32_t>(0x0564) != hi) {
      hi = _device.rtw_read<uint32_t>(0x0564);
      lo = _device.rtw_read<uint32_t>(0x0560);
    }
    return (static_cast<uint64_t>(hi) << 32) | lo;
  };
  uint64_t nt = read_tsf() - static_cast<uint64_t>(off);
  uint8_t bc = _device.rtw_read8(0x0550 /* REG_BCN_CTRL */);
  _device.rtw_write8(0x0550, static_cast<uint8_t>(bc & ~(1u << 3)));
  _device.rtw_write<uint32_t>(0x0560, static_cast<uint32_t>(nt));
  _device.rtw_write<uint32_t>(0x0564, static_cast<uint32_t>(nt >> 32));
  _device.rtw_write8(0x0550, static_cast<uint8_t>(bc | (1u << 3)));  // re-latch
  uint64_t back = read_tsf() + static_cast<uint64_t>(off);  // original timeline
  _device.rtw_write<uint32_t>(0x0560, static_cast<uint32_t>(back));
  _device.rtw_write<uint32_t>(0x0564, static_cast<uint32_t>(back >> 32));
  /* The J2 engine dropped its bcn-valid latch on the re-latch — re-arm it. */
  if (!redownload_beacon_locked())
    return 0;
  /* The TBTT grid now sits at TSF % period == off (vs the restored TSF) —
   * record it for the coarse path's phase alignment. */
  _tbtt_off_us = off;
  _logger->info("beacon(J2): TBTT pinned to TSF%%interval == {} us "
                "(TSF-preserving; requested {})", (long long)off, offset_us);
  return static_cast<int32_t>(off);
}

void RtlJaguar2Device::SetCcaMode(bool disabled) {
  std::lock_guard<std::mutex> lk(_reg_mu);
  /* Both MAC carrier-sense bits in REG_TX_PTCL_CTRL: primary CCA 0x520[14] +
   * EDCCA [15], plus EDCCA_MSK_COUNTDOWN 0x524[11]. 0x520 is the same HalMAC
   * layout as the on-air-validated Jaguar3, which is why the register writes
   * are shared. Which of the two bits actually stops an injector is NOT:
   * Jaguar3 and Jaguar1 measure opposite answers (see CLAUDE.md), and this
   * family has no measurement of its own, so nothing here should be read as
   * one. Jaguar2 has not ported the per-gate split — SetCcaGates is the
   * not-ported default and this stays all-or-nothing. */
  uint32_t v520 = _device.rtw_read<uint32_t>(0x0520);
  uint32_t v524 = _device.rtw_read<uint32_t>(0x0524);
  if (disabled) { v520 |= (1u << 15) | (1u << 14); v524 &= ~(1u << 11); }
  else          { v520 &= ~((1u << 15) | (1u << 14)); v524 |= (1u << 11); }
  _device.rtw_write<uint32_t>(0x0520, v520);
  _device.rtw_write<uint32_t>(0x0524, v524);
  _logger->info("Jaguar2: MAC carrier-sense {}",
                disabled ? "DISABLED (dis_cca: CCA+EDCCA)" : "enabled (default)");
}

uint64_t RtlJaguar2Device::ReadTsf() {
  /* REG_TSFTR 0x0560 (low) / 0x0564 (high); hi/lo/hi with a wrap retry. Under
   * _reg_mu (shared with the coex/thermal tick). NB starved to 0 under a heavy
   * RX bulk-IN flood — reliable from a quiet TX. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  return devourer::read_tsftr(_device);
}

bool RtlJaguar2Device::WriteTsf(uint64_t tsf) {
  /* REG_TSFTR, serialized on _reg_mu against the coex/thermal tick. The
   * counter keeps running, so this sets it to ~tsf. Readback-measured on the
   * RTL8822B over USB; the 8821C (USB and the 8821CE's PCIe) rides the same
   * pair and is not separately measured. Success rule, including the PCIe
   * readback: devourer::write_tsftr. */
  std::lock_guard<std::mutex> lk(_reg_mu);
  return devourer::write_tsftr(_device, tsf);
}

void RtlJaguar2Device::Stop() {
  /* The armed window dies with the session. Nothing else forgets it:
   * with_ccx gates on _brought_up, which Stop() does not clear, so a window
   * armed before a Stop stays visible afterwards and the next retune's note
   * hands the caller a spoil reason earned by a session that no longer
   * exists. Measured on an RTL8822BU with this reset removed: an
   * arm/Stop/retune/read sequence reports spoil=retuned; with it, none.
   *
   * Note this Stop does NOT tear the chip down — it only joins the runtime
   * threads below — so after the reset the sampled path still answers, with
   * a live 2 ms window. That is why the on-air `revive` arm asserts the spoil
   * REASON rather than the reading's validity. Scoped; neither joined thread
   * takes the CCX lock.
   *
   * What this does NOT close: no lock spans this Stop(), so a concurrent
   * ArmChannelBusy can still land after the reset and during teardown, and
   * with_ccx gates on _brought_up, which nothing here clears — so an arm
   * issued AFTER a Stop still succeeds against a torn-down chip.
   * ArmChannelBusy is single-control-thread by contract (IRadio.h); closing
   * the rest means clearing _brought_up, which gates other paths. The
   * contract and this residual are both at IRadio::ArmChannelBusy. */
  {
    std::lock_guard<std::mutex> ccx(busy_window_mutex());
    busy_window_reset();
  }
  stop_pwrtrack();
  stop_dig();
  /* This Stop leaves the chip powered, so a station arm would outlive the
   * session: port 0 on MACID = own / Infra keeps acknowledging for the
   * station after the process has gone. Clear it here (best effort; a
   * failure is logged by the clear). A new arm is refused until the next
   * bring-up. */
  {
    std::lock_guard<std::mutex> lk(_reg_mu);
    _station_ready = false;
    if (_station.armed())
      (void)_station.clear(_device, _logger, "Jaguar2");
  }
  pcie_quiesce();
}

void RtlJaguar2Device::SetTxMode(const devourer::TxMode &mode) {
  _tx_mode_default = mode;
}

void RtlJaguar2Device::ClearTxMode() { _tx_mode_default.reset(); }
