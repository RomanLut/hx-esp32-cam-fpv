#include "RtlKestrelDevice.h"

#include <chrono>
#include <thread>
#include <climits> /* INT_MIN = "no radiotap DBM_TX_POWER" sentinel */
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include "FrameParserKestrel.h"
#include "KestrelLe.h"
#include "RadiotapBuilder.h" /* build_stream_radiotap — host-injected trigger */
#include "RadiotapPeek.h"
#include "RxParseAbort.h" /* rx.parse_abort — abandoned-aggregate event */
#include "RateDefinitions.h" /* MGN_* rate enum */
#include "MacRegAx.h"
#include "SignalStop.h" /* g_devourer_should_stop — set by demo signal handlers */
#include "RxPacket.h"
#include "TxDescKestrel.h"
#include "TxReportKestrel.h"
#include "ieee80211_radiotap.h" /* radiotap iterator + field ids */

namespace {

/* The canonical injection source address (examples/tx/main.cpp beacon SA); the
 * WD macid-0 ADDR_CAM entry programmed in InitWrite resolves to it. Shared by
 * the self-STA registration and the host-injected Basic Trigger's TA. */
constexpr uint8_t kInjectSA[6] = {0x57, 0x42, 0x75, 0x05, 0xd6, 0x00};

/* mac_ax get_chip_info() register pair (reference/rtl8852bu
 * phl/hal_g6/mac/mac_ax.c + mac_reg_ax.h). R_AX_SYS_CHIPINFO shares the
 * 0x00FC address with the 11ac SYS_CFG2 dispatch byte — but the value space
 * is the AX D-die id, not the 11ac chip-id. */
constexpr uint16_t kRegSysChipInfo = 0x00FC; /* R_AX_SYS_CHIPINFO */
constexpr uint16_t kRegSysCfg1Hi = 0x00F1;   /* R_AX_SYS_CFG1 + 1 */

const char *die_name(uint8_t die_id) {
  switch (die_id) {
  case 0x50:
    return "8852A";
  case 0x51:
    return "8852B";
  case 0x52:
    return "8852C";
  case 0x54:
    return "8851B";
  default:
    return "unknown";
  }
}

} /* namespace */

RtlKestrelDevice::RtlKestrelDevice(RtlAdapter device, Logger_t logger,
                                   kestrel::ChipVariant variant,
                                   devourer::DeviceConfig cfg)
    : _device{device}, _logger{logger}, _variant{variant},
      _cfg{std::move(cfg)}, _hal{device, logger, variant} {
  /* The AX chips need a bulk-OUT transfer of an exact max-packet-size
   * multiple ended with a zero-length packet, as the vendor drivers do for
   * every TX URB: data frames, H2C and firmware download alike. */
  _device.set_tx_sync_zlp(true);
  /* Confirm the PID-selected variant against the on-chip die id (the PID
   * table is authoritative for dispatch; this catches a mislabeled board or a
   * stale table row before any bring-up write happens). */
  const auto info = ReadChipInfo();
  if (!info.matches(_variant))
    _logger->warn("Kestrel: PID-selected variant {} but die-id 0x{:02x} ({}) "
                  "— check the KestrelUsbIds table row for this adapter",
                  _variant == kestrel::ChipVariant::C8852B ? "8852B" : "8852C",
                  info.die_id, die_name(info.die_id));
  else
    _logger->info("Kestrel: die-id 0x{:02x} ({}), cut {}", info.die_id,
                  die_name(info.die_id), info.cut);
  /* FastRetune firmware IO-offload (8852B same-sub-band hop). Armed here so it
   * covers every bring-up path; a no-op on the 8852C / relock path. */
  _hal.set_kfr_ofld(_cfg.tuning.kestrel_fastretune_ofld != 0);
  /* DEVOURER_TX_PWR on Kestrel = the fixed BB TX power in whole dBm (distinct
   * from the Jaguar2 TXAGC-index meaning). Applied at every set_channel. */
  if (_cfg.tx.power_index.has_value())
    _hal.set_default_txpwr_dbm(*_cfg.tx.power_index);
  /* The AX DATA_TXCNT_LMT field holds ATTEMPTS in 6 bits, so this family's
   * retry ceiling is 62 (63 attempts) — one below the 11ac dies' 63. Clamp
   * once here (send_packet reads the stored copy) and say so, rather than
   * silently delivering 62 where the knob's 0..63 grammar promised 63. */
  if (_cfg.tx.retry_limit > 62) {
    _logger->warn("Kestrel: DEVOURER_TX_RETRY_LIMIT={} exceeds this family's "
                  "ceiling of 62 retries (the AX field counts attempts, 6 "
                  "bits) — clamped to 62",
                  _cfg.tx.retry_limit);
    _cfg.tx.retry_limit = 62;
  }
}

RtlKestrelDevice::~RtlKestrelDevice() {
  /* Cancel + join a pending test disarm before the transport is quiesced
   * under it (Stop() does the same; a caller may skip Stop()). */
  _ack_disarm_thread = {};
  /* Inert on this generation (its send path is synchronous), but the invariant
   * belongs to every device: nothing gets released while a transfer the
   * transport still owns is outstanding. */
  _device.quiesce_tx();
  _rx_stop = true;
  stop_wp_drain();
  pcie_quiesce();
}

void RtlKestrelDevice::pcie_quiesce() {
  if (_device.is_usb() || _pcie_quiesced)
    return;
  /* The reap loop runs on the caller's Init/StartRxLoop thread and checks
   * _rx_stop every pass; give it a bounded moment to return before the ring
   * indices are cleared under it. */
  _rx_stop = true;
  for (int i = 0; i < 200 && _rx_running.load(); i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (_rx_running.load())
    _logger->warn("Kestrel PCIe: RX loop still running after 2 s — stopping "
                  "DMA under it");
  _pcie_quiesced = true;
  _hal.pcie_deinit();
}

void RtlKestrelDevice::start_wp_drain() {
  if (_wp_drain_thread.joinable())
    return; /* already draining */
  _wp_drain_stop = false;
  _wp_drain_thread = std::thread([this]() {
    /* Consume the bulk-IN so the fw's TX WP-release reports (rpkt_type=7,
     * TX_PD_RELEASE_HOST) recycle the transmitted frames' WD/PLE pages. A no-op
     * callback suffices — completing each bulk-IN URB does the recycle. */
    _device.bulk_read_async_loop(
        16384, 8, [](const uint8_t *, int) {},
        [this]() -> bool { return _wp_drain_stop || g_devourer_should_stop; });
  });
  _logger->info("Kestrel: WP-release drain started (recycles TX pages)");
}

void RtlKestrelDevice::stop_wp_drain() {
  if (!_wp_drain_thread.joinable())
    return;
  _wp_drain_stop = true;
  _wp_drain_thread.join();
}

kestrel::ChipInfo RtlKestrelDevice::ReadChipInfo() {
  kestrel::ChipInfo info{};
  info.die_id = _device.rtw_read8(kRegSysChipInfo);
  info.cut = static_cast<uint8_t>(_device.rtw_read8(kRegSysCfg1Hi) >> 4);
  return info;
}

bool RtlKestrelDevice::PowerOnAndReadEfuse(kestrel::EfuseInfo &out) {
  if (!_hal.power_on())
    return false;
  return _hal.read_efuse(out);
}

bool RtlKestrelDevice::PowerOnEfuseAndFw(kestrel::EfuseInfo &out) {
  /* Vendor order: efuse is processed AFTER the MAC hal init
   * (rtl8852b_halinit.c:556) — FWDL first, then the efuse dump. */
  if (!_hal.power_on())
    return false;
  if (!_hal.download_firmware(_hal.read_cut()))
    return false;
  return _hal.read_efuse(out);
}

bool RtlKestrelDevice::PowerOnFwAndTrx(kestrel::EfuseInfo &out) {
  /* mac_hal_init order (init.c:336): pwr -> [pre-init+FWDL inside
   * download_firmware] -> set_enable_bb_rf -> sys_init -> trx_init ->
   * feat_init (host-side no-op) -> intf_init (usb) -> [efuse after]. */
  if (!_hal.power_on())
    return false;
  if (!_hal.download_firmware(_hal.read_cut()))
    return false;
  _hal.enable_bb_rf();
  _hal.mac_sys_init();
  if (!_hal.trx_dmac_init())
    return false;
  if (!_hal.trx_cmac_rx_init())
    return false;
  _hal.intf_init();
  _hal.fw_err_state("post-mac-hal-init");
  return _hal.read_efuse(out);
}

bool RtlKestrelDevice::PowerOnTrxAndPhy(kestrel::EfuseInfo &out) {
  if (!PowerOnFwAndTrx(out))
    return false;
  return _hal.phy_bb_rf_init(out.rfe_type, _hal.read_cut());
}


bool RtlKestrelDevice::BringUpCheckingFwHalt(
    const char *what, const std::function<bool()> &once) {
  /* The redo is measured on USB only (the 8852CE ring re-init under it is
   * not), so on PCIe a halt fails the bring-up instead. */
  const int attempts = _device.is_usb() ? kFwHaltAttempts : 1;
  for (int attempt = 1; attempt <= attempts; ++attempt) {
    if (attempt > 1)
      _hal.reset_for_rebringup();
    /* A failed or throwing pass (or halt probe) stops the drain
     * BringUpMonitorOnce started. */
    bool up = false;
    uint32_t err = 0;
    try {
      up = once();
      if (up)
        err = _hal.fw_err_state(what);
    } catch (...) {
      stop_wp_drain();
      throw;
    }
    if (!up) {
      stop_wp_drain();
      return false;
    }
    if (err == 0) {
      if (attempt > 1)
        _logger->info("Kestrel: {} clean on attempt {}", what, attempt);
      return true;
    }
    /* Seen on the 8852C (TX50UH) without the early bulk-IN drain:
     * DMAC_ERR_ISR B_AX_HAXIDMA_ERR_FLAG during the BB/RF table load, err
     * 0x999 (L1_PREERR_DMAC), then a fw assert (0x3xxxxxxx). The redo saved
     * most such runs but not all, so it is a safety net, not the fix; it has
     * not fired with the drain (docs/8852c-quirks.md). */
    _logger->warn("Kestrel: firmware halted during {} (attempt {}/{}, "
                  "HALT_C2H 0x{:08x}){}",
                  what, attempt, attempts, err,
                  attempt < attempts ? "; redoing it from power_on" : "");
    _brought_up = false;
    _tx_up = false;
    stop_wp_drain();
  }
  _logger->error("Kestrel: firmware halted on all {} attempt(s) of {}",
                 attempts, what);
  return false;
}

bool RtlKestrelDevice::BringUpMonitor(SelectedChannel channel) {
  return BringUpCheckingFwHalt("monitor bring-up",
                               [&] { return BringUpMonitorOnce(channel); });
}

bool RtlKestrelDevice::BringUpMonitorOnce(SelectedChannel channel) {
  _channel = channel;
  /* hal_start_8852b order (rtl8852b_halinit.c:508): mac_hal_init [pwr ->
   * FWDL -> enable_bb_rf -> sys_init -> trx_init -> intf_init] -> efuse ->
   * BB/RF tables -> channel. */
  if (!PowerOnFwAndTrx(_efuse))
    return false;
  /* Drain the bulk-IN from here on: once intf_init has armed the USB RX
   * path, nothing in the bring-up reads it, and the 8852C flags its RX DMA
   * stuck (HAXI_IDCT B_AX_RXMDA_STUCK_IDCT -> DMAC_ERR_ISR HAXIDMA_ERR ->
   * L1 0x999 -> fw assert 0x30000024) during the H2C-heavy BB/RF table load. */
  if (_device.is_usb())
    start_wp_drain();
  if (!_hal.phy_bb_rf_init(_efuse.rfe_type, _hal.read_cut()))
    return false;
  /* halrf RFK: DAC/ADC DC-offset calibration (vendored halrf DACK + RX-DCK)
   * — once after the BB/RF tables, before the channel set. Removes the ADC DC
   * term the CCA energy detector reads as busy. */
  _hal.dac_cal();
  /* Vendor timing: arm the SER error IMR only after the BB/RF tables. */
  _hal.enable_ser_imr();
  /* set_host_rpr (mac_trx_init tail, after the IMR) — enable the fw's WD/PLE
   * page-release path so sustained TX doesn't stall when the bulk-OUT page pool
   * fills after ~103 frames. */
  _hal.set_host_rpr();
  if (!_hal.set_channel(channel.Channel, channel.ChannelWidth, channel.ChannelOffset, channel.Band))
    return false;
  _brought_up = true;
  return true;
}

/* TX-scheduler enablement — split out of BringUpMonitor because sch_tx_en()
 * clears the CCA gates (R_AX_CCA_CFG_0 B_AX_CCA_ALL_EN) to unfreeze the CSMA
 * backoff for injection, and clearing CCA ALSO disables RX energy detection —
 * a pure-monitor RX loop that ran it went deaf (zero bulk-IN completions on
 * every band). Only the TX path (InitWrite) needs it; RX-only keeps CCA on.
 * Carrier-sense TX (CCA on during TX) returns with the RX-DCK/DACK-backed
 * energy-detector calibration. */
void RtlKestrelDevice::EnableTxScheduler() {
  /* mac_port_init (mport.c) — enable the CMAC PORT so the transmit engine has a
   * BSS/PTCL context. Without it the CMAC queues frames but never airs them,
   * and the mgmt bulk-OUT stalls at ~103 (the page pool fills with never-
   * released frames). NO_LINK port-0 is enough for self-sourced injection. */
  _hal.port_init();
  /* Enable the scheduler contention TX queues (R_AX_CTN_TXEN) so mgmt/data
   * frames can actually contend for the medium; also clears the CCA TX gates. */
  _hal.sch_tx_en();
}

void RtlKestrelDevice::Init(Action_ParsedRadioPacket packetProcessor,
                            SelectedChannel channel) {
  /* esp32-cam-fpv local patch: a stop request is sticky and is NOT cleared
   * here. A StopRxLoop() that lands before this point (an adapter unplugged
   * or a transport stopped right after the RX thread started) was otherwise
   * discarded, the loop started anyway and the owner's join() hung forever.
   * The GS never restarts RX on the same object, so stopping is one-shot. */
  if (!BringUpMonitor(channel)) {
    _logger->error("Kestrel: monitor bring-up failed");
    return;
  }
  arm_configured_ack_responder(); /* DEVOURER_ACK_RESPONDER */
  /* Measurement-only live disarm, started after the arm so even a zero delay
   * cannot clear before it. The stop token bounds shutdown on a long delay. */
  if (_ack_disarm_after_ms) {
    const uint32_t delay_ms = *_ack_disarm_after_ms;
    _ack_disarm_after_ms.reset();
    _ack_disarm_thread = std::jthread([this, delay_ms](std::stop_token stop) {
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(delay_ms);
      while (!stop.stop_requested() &&
             std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
      if (stop.stop_requested())
        return;
      _logger->info("DEVOURER_ACK_DISARM_AFTER_MS: disarming Kestrel ACK "
                    "responder {} ms after completed bring-up", delay_ms);
      ClearAckResponder();
    });
  }
  start_rx_loop(std::move(packetProcessor), false);
}

void RtlKestrelDevice::InitWrite(SelectedChannel channel) {
  /* TX bring-up = the full monitor bring-up (the CMAC init already stands up
   * the scheduler/tmac/trxptcl/ptcl TX path) minus the RX loop. Then resolve
   * the band-0 mgmt bulk-OUT endpoint (BULKOUTID0 = 0th bulk-OUT per
   * get_bulkout_id_8852b). */
  /* A refused bring-up is an exception here as on every other generation
   * (the IRadio contract the demos rely on): a caller that went on to
   * send_packet would otherwise learn of it one refused frame at a time. */
  /* The firmware-halt check runs after the TX half too, so a halt anywhere
   * in the whole bring-up redoes all of it. */
  if (!BringUpCheckingFwHalt("TX bring-up", [&] {
        if (!BringUpMonitorOnce(channel))
          return false;
        InitWriteTail(channel);
        return true;
      })) {
    _logger->error("Kestrel: TX bring-up failed");
    throw std::runtime_error("Kestrel TX bring-up failed (BringUpMonitor)");
  }
}

void RtlKestrelDevice::InitWriteTail(SelectedChannel channel) {
  /* TX-only: enable the CMAC port + scheduler contention queues. Kept out
   * of BringUpMonitor so the pure-monitor RX path keeps CCA on and can
   * actually hear frames.
   *
   * Carrier-sense default: the 8852C die runs the standards-compliant
   * default — gates STAY ON unless DEVOURER_DIS_CCA (witness-measured on
   * the 8832CU: full-rate TX with all gates on from bring-up, 2106
   * frames/12 s, and real deferral under a co-channel flood, 35 vs 83
   * frames vs dis_cca — the same both-directions proof as the other
   * generations; the bring-up's DACK/RX-DCK/ADDCK suffice, no IQK/DPK
   * needed). The 8852B die keeps the gates cleared until its arm of
   * tests/kestrel_cca_default_check.sh runs — unmeasured, not incapable.
   * DEVOURER_KESTREL_CCA_ON forces gates-on on either die (the B-die
   * measurement lever). */
  /* DEVOURER_DIS_CCA is the explicit override and beats everything,
   * including the KESTREL_CCA_ON measurement lever — one knob, one final
   * state, and the bring-up log matches it. */
  const bool cca_on = !_cfg.tuning.disable_cca &&
                      (_cfg.debug.kestrel_cca_on ||
                       _variant == kestrel::ChipVariant::C8852C);
  _hal.set_cca_on(cca_on, /*default_unmeasured=*/!cca_on &&
                              !_cfg.tuning.disable_cca);
  EnableTxScheduler();
  /* DEVOURER_DIS_CCA: set_cca_on(false) already cleared the gates; this
   * re-asserts explicitly (idempotent) when the knob is set. */
  if (_cfg.tuning.disable_cca)
    SetCcaMode(true);
  /* ACK window (DEVOURER_ACK_TIMEOUT_US): one library default on every
   * generation — byte0 of R_AX_RSP_CHK_SIG (the field the vendor's
   * narrowband path scales); see the DeviceConfig field doc. */
  _device.rtw_write8(0xCC00, static_cast<uint8_t>(
      _cfg.tx.ack_timeout_us > 255   ? 255
      : _cfg.tx.ack_timeout_us < 1 ? 1
                                     : _cfg.tx.ack_timeout_us));
  if (_device.is_usb()) {
    _tx_mgmt_q = _device.nth_bulk_out_ep(0); /* B0MG -> BULKOUTID0 */
    _tx_data_q = _device.nth_bulk_out_ep(3); /* ACH0 -> BULKOUTID3 */
    if (_tx_mgmt_q == 0) {
      _logger->error("Kestrel: no bulk-OUT endpoint for mgmt TX");
      throw std::runtime_error("Kestrel TX bring-up failed (no mgmt bulk-OUT endpoint)");
    }
    _tx_data_ok = _tx_data_q != 0;
  } else {
    /* PCIe: the queue handle is the AX DMA channel (PcieDmaAx routes on it). */
    _tx_mgmt_q = kestrel::MAC_AX_DMA_B0MG;
    _tx_data_q = kestrel::MAC_AX_DATA_CH0;
    _tx_data_ok = true;
  }
  _tx_up = true;
  /* Register a station-role MACID with the fw (mac_fw_role_maintain, CREATE)
   * so the per-MACID frame-stat engine tracks our injected frames — the
   * linchpin for the USR_TX_RPT report firing (and, later, data TX + power-by-
   * rate). Then enable the per-user TX report (freerun TX-egress timestamps);
   * the C2H reports are decoded in handle_c2h when the RX loop is up. */
  _hal.register_sta_role(0, 0, 0);
  /* The rest of _add_role: program the ADDR_CAM entry + CMAC control table for
   * macid 0 (the WD macid our descriptors carry). This is what actually gives
   * the TX engine an antenna path (cctl ntx_path_en) + BSS/rate context, so
   * queued frames air and their PLE pages release — without it the mgmt
   * bulk-OUT stalls deterministically at ~103. SA = the canonical injection
   * source address (examples/tx/main.cpp beacon SA). */
  _hal.add_self_sta(kInjectSA, /*macid=*/0);
  _hal.enable_tx_report(kestrel::reg::USR_TX_RPT_MODE_PERIOD, 0, 0);
  /* Diagnostic (DEVOURER_KESTREL_FWLOG): route the fw log to C2H packets to
   * probe whether async packet-C2H reaches the host at all (task #12/#236). */
  if (_cfg.debug.kestrel_fw_log)
    _hal.enable_fw_log_c2h();
  /* Arm the HE sounding engine (mac_init_snd_mer/_mee): the beamformer CSI-parse
   * offsets + beamformee response/CSI options so StartSounding can air an
   * NDPA -> NDP -> BFRP sequence and receive the report HE TB PPDU. Idempotent
   * register writes on otherwise-unused CMAC sounding regs; matches the vendor
   * init order (mac_init_snd at bring-up). */
  _hal.init_sounding();
  _logger->info("Kestrel: TX ready on ch{} — mgmt {} 0x{:02x} data 0x{:02x}",
                channel.Channel, _device.is_usb() ? "ep" : "dma-ch", _tx_mgmt_q,
                _tx_data_q);
  /* One-shot thermal snapshot at bring-up (RF 0x42 meter vs efuse baseline) —
   * the PA-heating baseline for the TX-heavy link. */
  {
    const auto t = GetThermalStatus();
    _logger->info("Kestrel thermal: raw={} baseline={} delta={}", t.raw,
                  t.valid ? t.baseline : 0xFF, t.valid ? t.delta : 0);
  }
  /* Start draining the bulk-IN so the fw's per-frame WP-release reports recycle
   * the TX pages (else sustained mgmt TX stalls after ~103 frames). If the
   * caller later runs StartRxLoop, it takes over the bulk-IN (handoff). On
   * PCIe the release reports arrive on the RPQ ring, which the transport reaps
   * inside every send — no drain thread. */
  if (_device.is_usb())
    start_wp_drain();
  arm_configured_ack_responder(); /* DEVOURER_ACK_RESPONDER */
}

void RtlKestrelDevice::StartRxLoop(Action_ParsedRadioPacket packetProcessor) {
  /* esp32-cam-fpv local patch: honour a pending stop instead of clearing it
   * as stale (see the note at Init). */
  start_rx_loop(std::move(packetProcessor), false);
}

void RtlKestrelDevice::start_rx_loop(Action_ParsedRadioPacket packetProcessor, bool clear_stale) {
  _rx_loop_started = true; /* esp32-cam-fpv local patch: see IRadio */
  /* A signal has already landed: skip the setup below rather than build it
   * for a loop whose own predicate would exit on its first pass. */
  if (g_devourer_should_stop)
    return;

  if (clear_stale) {
    _rx_stop = false;
  } else if (_rx_stop) {
    /* Stop requested during Init must prevent its receive loop from starting */
    return;
  }

  /* Take the bulk-IN over from the TX WP-release drain (this loop also consumes
   * rpkt_type=7 releases) so the two never read the endpoint concurrently. */
  stop_wp_drain();

  _logger->info("Kestrel: starting RX loop on ch{}", _channel.Channel);
  /* Async bulk-IN ring; walk each aggregate with the 11ax rxd parser. The
   * buffer must hold a full RXAGG aggregate (the 8852C LEN_TH is ~20 KB), or
   * large aggregates overflow/truncate and RX delivery stalls. */
  /* Per-die drv_info granularity (vendor RX_DESC_DRV_INFO_UNIT_8852{B,C}):
   * 8 bytes on the 8852B, 16 on the 8852C — the one RX-descriptor layout
   * divergence between the dies. */
  const uint16_t drv_info_unit =
      _variant == kestrel::ChipVariant::C8852C ? 16 : 8;
  long long parse_aborts = 0;

  /* PPDU-status pairing (vendor phl_rx.c, the psts_info sts_ent queues): the
   * MAC delivers a PPDU's WIFI frame(s) FIRST and its PPDU-status report
   * after them, in a later RX buffer (measured on an RTL8852CE: ~140 us
   * later). The frames of the PPDU in flight are held (copied — the DMA
   * buffer is recycled) until the status with the same ppdu_cnt arrives, then
   * delivered carrying it. The vendor's sanity match (rate/bw/gi_ltf/ppdu_type)
   * guards against a lost status pairing with a later PPDU of the same 3-bit
   * count. Held frames go out WITHOUT a status (rssi/snr/evm 0 = no
   * measurement, the convention every consumer already skips) when a frame of
   * another PPDU or a non-matching status arrives, after kHoldMax of RX idle,
   * and when the loop exits — so no frame is ever dropped or reordered.
   * held_mu: on USB's spsc RX mode on_data runs on a consumer thread while the
   * stop predicate (the idle flush) runs on the event thread. */
  struct HeldRx {
    std::vector<uint8_t> bytes;
    Packet p{}; /* value-initialized: rx_pkt_attrib's plain fields read 0 */
  };
  std::mutex held_mu;
  std::vector<HeldRx> held;
  kestrel::KestrelRxFrame held_hdr; /* the held PPDU's descriptor fields */
  std::chrono::steady_clock::time_point held_since{};
  constexpr auto kHoldMax = std::chrono::milliseconds(2);
  auto deliver_held = [&](const kestrel::KestrelPhySts *ps) {
    for (HeldRx &h : held) {
      Packet &p = h.p;
      for (int i = 0; i < 4; i++) {
        p.RxAtrib.rssi[i] = ps ? ps->rssi[i] : 0;
        p.RxAtrib.snr[i] = ps ? ps->snr[i] : 0;
        p.RxAtrib.evm[i] = ps ? ps->evm[i] : 0;
      }
      /* Window aggregates fold CRC-clean frames only (the Jaguar
       * convention): a garbled frame's status would bias the means and the
       * active-chain classification.
       *
       * _rxq: passive rssi-snr floor + LinkHealth, fed path-A RSSI +
       * the IE01 average SNR (the all-paths quantity the passive floor
       * was validated against; per-path SNR goes to _rxpaths instead).
       * A frame with no IE_01 SNR (snr_avg=0) still counts toward RSSI.
       * _rxpaths: per-antenna window means (GetActiveRxPaths). Both
       * dies are 2 RX chains; C/D read 0 and are excluded by n_chains. */
      if (ps && !p.RxAtrib.crc_err) {
        if (ps->rssi[0] > 0)
          _rxq.add(ps->rssi[0], ps->snr_avg, 0);
        _rxpaths.add(p.RxAtrib.rssi, p.RxAtrib.snr, p.RxAtrib.evm, 2);
      }
      p.Data = std::span<uint8_t>(h.bytes.data(), h.bytes.size());
      if (packetProcessor)
        packetProcessor(p);
    }
    held.clear();
  };
  /* The idle flush rides the stop predicate: have USB poll it at least every
   * 1 ms (its default event wait is 100 ms), so kHoldMax holds on both buses. */
  _device.set_rx_max_wait_us(1000);
  _rx_running = true;
  struct RunningGuard {
    std::atomic<bool> &f;
    ~RunningGuard() { f = false; }
  } running_guard{_rx_running};
  _device.bulk_read_async_loop(
      32768, 8,
      [&, drv_info_unit](const uint8_t *data, int n) {
        std::lock_guard<std::mutex> held_lk(held_mu);
        uint32_t off = 0;
        while (off + 16 <= static_cast<uint32_t>(n)) {
          kestrel::KestrelRxFrame f;
          if (!kestrel::parse_rx_8852b(data + off, static_cast<size_t>(n) - off,
                                       f, drv_info_unit)) {
            devourer::emit_rx_parse_abort(_logger->events(), data + off,
                                          static_cast<size_t>(n) - off, off, n,
                                          f.payload_len, f.drvinfo_size,
                                          f.shift, parse_aborts);
            break;
          }
          if (f.rpkt_type == kestrel::RPKT_TYPE_PPDU && f.payload_len >= 8) {
            /* Full physts parse (header per-path rssi_td + IE01 avg SNR +
             * IE04..07 per-path SNR/EVM pages) — kestrel::parse_physts_8852.
             * Cached for the following WIFI frame(s) in the aggregate.
             * On-air-validated on BOTH dies for the header + IE_01 offsets
             * (passive floor cross-matches the NHM floor within ~1 dB): the
             * C8852C physts is bit-identical to the C8852B once its measurement
             * engine is brought up (the 8852C branch in
             * kestrel_halbb_rx_bringup + the R_AX_PPDU_STAT no-APP-prepend
             * config in bb_reset_all) — same header, same IE walk. */
            kestrel::KestrelPhySts ps;
            const bool ps_ok = kestrel::parse_physts_8852(
                f.payload, f.payload_len,
                _variant == kestrel::ChipVariant::C8852C, ps);
            if (!held.empty())
              deliver_held(kestrel::same_ppdu(f, held_hdr) && ps_ok ? &ps
                                                                     : nullptr);
            /* Trace: raw physts blobs (first few) — the IE-page ground truth
             * when a per-path metric reads 0 (is the page absent, or zero?). */
            static int physts_dumped = 0;
            if (physts_dumped < 4) {
              ++physts_dumped;
              std::string hex;
              const uint32_t n = f.payload_len < 96 ? f.payload_len : 96;
              hex.reserve(n * 2);
              for (uint32_t i = 0; i < n; i++) {
                static const char d[] = "0123456789abcdef";
                hex.push_back(d[f.payload[i] >> 4]);
                hex.push_back(d[f.payload[i] & 0xf]);
              }
              _logger->trace("Kestrel physts[{}B]: {}", f.payload_len, hex);
            }
          } else if (f.rpkt_type == kestrel::RPKT_TYPE_WIFI && packetProcessor) {
            if (!held.empty() && !kestrel::same_ppdu(f, held_hdr))
              deliver_held(nullptr); /* that PPDU's status never came */
            HeldRx h{};
            Packet &p = h.p;
            p.RxAtrib.pkt_len = static_cast<uint16_t>(f.payload_len);
            p.RxAtrib.crc_err = f.crc_err;
            p.RxAtrib.icv_err = f.icv_err;
            p.RxAtrib.data_rate = f.rx_rate; /* 9-bit AX code (HE >= 0x180) */
            p.RxAtrib.bw = f.bw;
            p.RxAtrib.ppdu_type = f.ppdu_type; /* 7=HE_SU 8=HE_ERSU */
            p.RxAtrib.ppdu_cnt = f.ppdu_cnt;
            p.RxAtrib.tsfl = f.freerun_cnt;
            h.bytes.assign(f.payload, f.payload + f.payload_len);
            if (held.empty()) {
              held_hdr = f;
              held_since = std::chrono::steady_clock::now();
            }
            held.push_back(std::move(h));
          } else if (f.rpkt_type == kestrel::RPKT_TYPE_C2H) {
            handle_c2h(f.payload, f.payload_len);
          }
          if (f.next_offset == 0)
            break;
          off += f.next_offset;
        }
      },
      /* Stop on StopRxLoop() or the demos' SIGINT/SIGTERM flag — the same
       * signal-flag pattern every generation's RX loop honours (without it the
       * harness's `timeout` SIGTERM never unblocks the loop). */
      [&]() -> bool {
        /* Polled every loop pass on the RX thread (PCIe: each idle poll;
         * USB: each <=100 ms event wait) — bounds a held frame's wait when
         * its status never arrives and nothing else is received. */
        {
          std::lock_guard<std::mutex> held_lk(held_mu);
          if (!held.empty() &&
              std::chrono::steady_clock::now() - held_since > kHoldMax)
            deliver_held(nullptr);
        }
        return _rx_stop || g_devourer_should_stop;
      });
  _device.set_rx_max_wait_us(0);
  std::lock_guard<std::mutex> held_lk(held_mu);
  deliver_held(nullptr);
}

void RtlKestrelDevice::SetMonitorChannel(SelectedChannel channel) {
  _channel = channel;
  _hal.set_channel(channel.Channel, channel.ChannelWidth, channel.ChannelOffset, channel.Band);
}

void RtlKestrelDevice::SetCcaMode(bool disabled) {
  /* RMW the MAC carrier-sense gate: R_AX_CCA_CFG_0 B_AX_CCA_ALL_EN = primary CCA
   * + sec20/40/80 + EDCCA (bits 0-4). Same field EnableTxScheduler clears for TX
   * injection, so this composes with it (last writer wins). Only 0xC340 — NOT the
   * 0xC390 per-phase EDCCA machinery (the Jaguar3 lesson: deeper CCA writes deafen
   * RX; B_AX_CCA_ALL_EN already covers EDCCA via bit 4). No lock: Kestrel is
   * lock-free on registers (the RX/WP-drain thread only touches the bulk-IN ep).
   * The TX default is already CCA-off; carrier-sense TX needs the un-ported
   * IQK/DPK cal to fully engage (see HalKestrel::sch_tx_en). */
  namespace r = kestrel::reg;
  uint32_t v = _device.rtw_read32(r::R_AX_CCA_CFG_0);
  if (disabled)
    v &= ~r::B_AX_CCA_ALL_EN;
  else
    v |= r::B_AX_CCA_ALL_EN;
  _device.rtw_write32(r::R_AX_CCA_CFG_0, v);
  _logger->info("Kestrel: MAC carrier-sense {} (CCA_CFG_0=0x{:08x})",
                disabled ? "DISABLED (dis_cca)" : "enabled", v);
}

bool RtlKestrelDevice::SetCcaGates(bool primary_disabled, bool edcca_disabled) {
  if (!_brought_up)
    return false;
  namespace r = kestrel::reg;
  constexpr uint32_t kPrimary =
      r::B_AX_CCA_EN | r::B_AX_SEC20_EN | r::B_AX_SEC40_EN | r::B_AX_SEC80_EN;
  uint32_t v = _device.rtw_read32(r::R_AX_CCA_CFG_0);
  v = primary_disabled ? (v & ~kPrimary) : (v | kPrimary);
  v = edcca_disabled ? (v & ~r::B_AX_EDCCA_EN) : (v | r::B_AX_EDCCA_EN);
  _device.rtw_write32(r::R_AX_CCA_CFG_0, v);
  _logger->info("Kestrel: CCA gates primary={} edcca={} (CCA_CFG_0=0x{:08x})",
                primary_disabled ? "off" : "on", edcca_disabled ? "off" : "on",
                v);
  return true;
}

bool RtlKestrelDevice::GetCcaGates(bool &primary_disabled,
                                   bool &edcca_disabled) {
  if (!_brought_up)
    return false;
  namespace r = kestrel::reg;
  const uint32_t v = _device.rtw_read32(r::R_AX_CCA_CFG_0);
  primary_disabled = (v & r::B_AX_CCA_EN) == 0;
  edcca_disabled = (v & r::B_AX_EDCCA_EN) == 0;
  return true;
}

namespace {
/* The BSSID half of the station the ACK responder registers. Nothing matches
 * on it (A1 alone selects the response), it only has to be a unicast address
 * distinct from the responder's own. */
constexpr uint8_t kAckResponderBssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
/* BSSID CAM entry of the responder's station: 1, apart from the injection
 * context's index 0 (peers use 0 too, and only the address entry selects the
 * response). The macid / ADDR_CAM slot is per die: ack_slot(). */
constexpr uint8_t kAckBssidCamIdx = 1;

std::string mac_text(const uint8_t *m) {
  char b[18];
  std::snprintf(b, sizeof b, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2],
                m[3], m[4], m[5]);
  return b;
}
} // namespace

bool RtlKestrelDevice::SetAckResponder(const devourer::MacAddr &mac) {
  namespace r = kestrel::reg;
  const uint8_t *m = mac.bytes.data();
  if (m[0] & 0x01u) {
    _logger->error("Kestrel: ACK responder needs a UNICAST MAC (I/G set in "
                   "{:02x}) - not armed", m[0]);
    return false;
  }
  if (!_brought_up) {
    _logger->error("Kestrel: ACK responder refused until bring-up "
                   "(Init/InitWrite) has finished");
    return false;
  }
  std::lock_guard<std::mutex> lock(_ack_mutex);
  uint8_t bssid[6];
  std::memcpy(bssid, kAckResponderBssid, sizeof bssid);
  if (std::memcmp(bssid, m, sizeof bssid) == 0)
    bssid[5] ^= 0x02;
  /* Clear the response-abort CCA gates: armed, the RMAC drops the SIFS ACK
   * whenever a check reads the medium busy (measured: a co-channel neighbour
   * AP, docs/kestrel-ack-responder.md). Saved once so a re-arm keeps the original. */
  const uint32_t resp0 = _device.rtw_read32(r::R_AX_TRXPTCL_RESP_0);
  if (!_ack_responder)
    _ack_resp0_saved = resp0;
  /* The 8852B firmware commits the station entry from H2C; the 8852C
   * firmware ignores the addr_cam H2C, so on that die the host writes it. */
  const bool host_cam = host_written_ack_cam();
  const bool sent =
      host_cam ? _hal.write_addr_cam_sta(ack_slot(), m, bssid, ack_slot(),
                                         kAckBssidCamIdx)
               : _hal.register_infra_sta(m, bssid, ack_slot(), ack_slot(),
                                         kAckBssidCamIdx);
  _device.rtw_write32(r::R_AX_TRXPTCL_RESP_0, resp0 & ~r::B_AX_RSP_CHK_ALL);
  /* Neither the H2Cs going out nor the host write says what the RMAC will
   * match: read the physical CAM entry back. The firmware applies its queue
   * asynchronously, so poll for a bounded time rather than read once. The
   * host-written entry is compared whole (the host knows every dword it
   * wrote); the firmware-committed one by VALID + address. */
  const auto holds = [&] {
    return host_cam ? _hal.addr_cam_sta_holds(ack_slot(), m, bssid,
                                              ack_slot(), kAckBssidCamIdx)
                    : _hal.addr_cam_holds(ack_slot(), m);
  };
  const auto t0 = std::chrono::steady_clock::now();
  bool committed = false;
  int polls = 0;
  while (sent && !(committed = holds()) &&
         std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(100)) {
    ++polls;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const auto waited_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - t0).count();
  _logger->debug("Kestrel: ACK responder CAM read-back {} after {} us ({} "
                 "re-reads)", committed ? "matched" : "did not match",
                 waited_us, polls);
  if (!sent || !committed) {
    if (host_cam)
      _logger->error("Kestrel: ACK responder for {} did not arm: the host "
                     "write of the ADDR_CAM entry {}", mac_text(m),
                     sent ? "does not read back" : "failed");
    else
      _logger->error("Kestrel: ACK responder for {} did not arm: the firmware "
                     "{} the ADDR_CAM entry (H2C {})",
                     mac_text(m),
                     sent ? "accepted but did not commit" : "refused",
                     sent ? "sent" : "failed");
    /* Roll back. On a retarget the previous address may still be committed
     * (a refused H2C leaves it in place), so verify it is gone too; whatever
     * is still held stays recorded for ClearAckResponder to retry. */
    devourer::MacAddr held[2] = {mac};
    size_t n = 1;
    if (_ack_responder && _ack_responder->bytes != mac.bytes)
      held[n++] = *_ack_responder;
    _ack_responder = disarm_ack_locked({held, n});
    return false;
  }
  _ack_responder = mac;
  _logger->info("Kestrel: hardware ACK responder armed for {} (macid {}, "
                "ADDR_CAM entry {} {}, read back after {} us)",
                mac_text(m), ack_slot(), ack_slot(),
                host_cam ? "written by the host" : "committed", waited_us);
  return true;
}

void RtlKestrelDevice::ClearAckResponder() {
  std::lock_guard<std::mutex> lock(_ack_mutex);
  if (!_ack_responder)
    return;
  const devourer::MacAddr mac = *_ack_responder;
  /* Forgotten only once the CAM read-back confirms it; a failed clear stays
   * armed on record so the next call retries. */
  _ack_responder = disarm_ack_locked({&mac, 1});
}

std::optional<devourer::MacAddr>
RtlKestrelDevice::disarm_ack_locked(std::span<const devourer::MacAddr> held) {
  namespace r = kestrel::reg;
  /* Disconnect the responder's station in the firmware (the 8852C never
   * registered one: its entry is host-written and its firmware does not touch
   * the CAM); the injection context at macid 0 is never touched. */
  if (!host_written_ack_cam())
    _hal.unregister_infra_sta(held.front().bytes.data(), ack_slot(),
                              ack_slot(), kAckBssidCamIdx);
  _device.rtw_write32(r::R_AX_TRXPTCL_RESP_0, _ack_resp0_saved);
  /* The 8852B firmware keeps a disconnected station's entry VALID (measured:
   * neither join_info(disconnect) + a NO_LINK addr_cam, nor a role REMOVE,
   * nor role CREATE + NO_LINK clears it), so the host clears VALID itself, as
   * the vendor's no-firmware mac_upd_addr_cam path writes the CAM; on the
   * 8852C that host clear is the whole disarm. The H2Cs
   * above land asynchronously (2-20 ms measured for the arm) and rewrite the
   * entry, so the clear repeats until the entry has read back empty for 50 ms
   * straight, well past that tail. The 150 ms bound only ends the wait while
   * the entry is still held; an entry that reads empty is always given its
   * full 50 ms, so the worst case is about 200 ms. */
  const auto still_held = [&]() -> const devourer::MacAddr * {
    for (const auto &a : held)
      if (_hal.addr_cam_holds(ack_slot(), a.bytes.data()))
        return &a;
    return nullptr;
  };
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  auto clean_since = t0;
  const devourer::MacAddr *left = nullptr;
  /* The address the entry last held; kept on record if the clear is not
   * confirmed, so the next ClearAckResponder retries it. */
  const devourer::MacAddr *last_held = &held.front();
  bool first = true;
  bool stable = false;
  for (;;) {
    if (first || left) {
      _hal.clear_addr_cam_entry(ack_slot());
      clean_since = clock::now();
      first = false;
    }
    left = still_held();
    if (left) {
      last_held = left;
      if (clock::now() - t0 >= std::chrono::milliseconds(150))
        break;
    } else if (clock::now() - clean_since >= std::chrono::milliseconds(50)) {
      stable = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  /* Success only once the entry has stayed empty for the whole interval: an
   * empty read right after a late rewrite was cleared is not a confirmation. */
  if (!stable) {
    _logger->warn("Kestrel: ACK responder clear did not take: ADDR_CAM entry "
                  "{} still holds {}, the MAC may keep answering for it "
                  "(ClearAckResponder retries)", ack_slot(),
                  mac_text(last_held->bytes.data()));
    return *last_held;
  }
  _logger->info("Kestrel: hardware ACK responder disarmed (ADDR_CAM entry {} "
                "no longer holds {})", ack_slot(),
                mac_text(held.front().bytes.data()));
  return std::nullopt;
}

void RtlKestrelDevice::arm_configured_ack_responder() {
  if (_cfg.rx.ack_responder && !SetAckResponder(*_cfg.rx.ack_responder))
    throw std::runtime_error(
        "Kestrel: configured ACK responder could not be armed");
}

RxEnergy RtlKestrelDevice::GetRxEnergy(bool with_nhm) {
  RxEnergy e; /* no phydm FA/CCA/IGI DIG monitor on Kestrel */
  /* DEVOURER_RX_NOISE_FLOOR — active/frame-free absolute floor via the halbb NHM
   * env-monitor. Frame-free, BB-driven, no clock-stop -> no wedge.
   * ~mntr_time (100 ms) of control-thread wait; opt-in. Guard to a plausible
   * idle-floor band so a not-ready/garbage report never emits a fake dBm.
   *
   * The C8852C NHM is band-limited to 2.4 GHz. On-air it reads correctly there
   * (cross-matches its passive floor within ~2 dB, stable), but on 5 GHz the
   * AGC drifts ~1.5 s after a channel tune and LOCKS the NHM ~24 dB high (a
   * bimodal gain-state lock, not a fixed offset the halbb SW path handles — it
   * treats the 8852C identically to the 8852B, and the physts RSSI is correct;
   * only a full set_channel re-tune resets it, and RX traffic re-drives it). So
   * the 8852C emits the NHM on 2.4 GHz and falls back to the passive rssi-snr
   * floor (GetRxQuality) on 5 GHz. The C8852B NHM is correct on both bands. */
  const bool nhm_supported =
      _variant == kestrel::ChipVariant::C8852B ||
      (_variant == kestrel::ChipVariant::C8852C && _channel.Channel <= 14);
  if (with_nhm && _cfg.rx.abs_noise_floor && nhm_supported) {
    int8_t nf = 0;
    if (_hal.nhm_noise_floor(nf) && nf <= -60 && nf >= -105) {
      e.abs_noise_floor_dbm = nf;
      e.valid_noise_floor = true;
    }
  }
  return e;
}

devourer::RxQuality RtlKestrelDevice::GetRxQuality() {
  /* Fuse the per-frame aggregate (passive rssi-snr floor + LinkHealth, fed by
   * the RX loop via _rxq) with the active NHM floor from GetRxEnergy. */
  return devourer::build_rx_quality(_rxq.snapshot(), GetRxEnergy(true));
}

void RtlKestrelDevice::FastRetune(uint8_t channel, bool /*cache_rf*/) {
  /* Lean path only for a same-band 20 MHz hop (RF channel switch); anything else
   * (band change or wide/narrow BW, where the center + BB config differ) takes
   * the full SetMonitorChannel. */
  const bool same_band = (_channel.Channel <= 14) == (channel <= 14);
  /* 80 MHz, 5 GHz, target inside the same block: only the primary moves. */
  if (same_band && channel > 14 && _channel.ChannelWidth == CHANNEL_WIDTH_80 &&
      _channel.Band != 6) {
    const auto block = [](int ch) { return ch - (((ch - 36) / 4) % 4) * 4; };
    if (block(channel) == block(_channel.Channel)) {
      if (channel != _channel.Channel)
        _hal.fast_set_primary_80(channel, static_cast<uint8_t>(block(channel) + 6));
      _channel.Channel = channel;
      return;
    }
  }
  if (!same_band || _channel.ChannelWidth != CHANNEL_WIDTH_20) {
    SelectedChannel c = _channel;
    c.Channel = channel;
    SetMonitorChannel(c);
    return;
  }
  _hal.fast_retune(channel);
  _channel.Channel = channel;
}

void RtlKestrelDevice::FastSetBandwidth(ChannelWidth_t bw) {
  /* Lean path only for the 20 <-> 5/10 MHz narrowband toggle (BB small-BW
   * field, same channel), so both ends must be narrow. Leaving a 40/80/160 MHz
   * channel moves the RF center and RF bw back to the primary and resets the
   * MAC width (RFMOD + TX sub-carrier), none of which the lean path touches:
   * from 149/80 it left RF18 on 155/80 and the MAC at 80 MHz. Any wide end
   * takes the full SetMonitorChannel. */
  const auto narrow = [](ChannelWidth_t w) {
    return w == CHANNEL_WIDTH_20 || w == CHANNEL_WIDTH_5 || w == CHANNEL_WIDTH_10;
  };
  if (!narrow(bw) || !narrow(_channel.ChannelWidth)) {
    SelectedChannel c = _channel;
    c.ChannelWidth = bw;
    SetMonitorChannel(c);
    return;
  }
  _hal.fast_set_bw(bw);
  _channel.ChannelWidth = bw;
}

void RtlKestrelDevice::SetTxMode(const devourer::TxMode &mode) {
  _tx_mode_default = mode;
}
void RtlKestrelDevice::ClearTxMode() { _tx_mode_default.reset(); }

devourer::ThermalStatus RtlKestrelDevice::GetThermalStatus() {
  devourer::ThermalStatus s;
  s.raw = _hal.read_thermal(/*path=*/0); /* RF path A */
  s.baseline = _efuse.thermal_a;
  s.valid = (s.baseline != 0xFF);
  if (s.valid)
    s.delta = static_cast<int>(s.raw) - static_cast<int>(s.baseline);
  return s;
}

void RtlKestrelDevice::handle_c2h(const uint8_t *payload, uint32_t len) {
  namespace r = kestrel::reg;
  if (payload == nullptr || len < 8)
    return;
  /* C2H fwcmd header (8B): dword0 = del_type | cat[1:0] | class[7:2] |
   * func[15:8] | seq (same layout as H2C). Route on class+func. */
  const uint32_t h0 = payload[0] | (payload[1] << 8) | (payload[2] << 16) |
                      (static_cast<uint32_t>(payload[3]) << 24);
  const uint8_t cat = (h0 >> r::H2C_HDR_CAT_SH) & 0x3;
  const uint8_t cls = (h0 >> r::H2C_HDR_CLASS_SH) & 0x3f;
  const uint8_t func = (h0 >> r::H2C_HDR_FUNC_SH) & 0xff;
  /* Diagnostic: every packet-C2H (rpkt_type=10) that reaches the host — proves
   * on-hardware whether the fw emits async packet-C2H at all, and its cat/cls/
   * func, independent of the specific report match below. */
  _logger->debug("Kestrel c2h.rx: cat={} cls=0x{:02x} func=0x{:02x} len={}",
                 cat, cls, func, len);
  /* The C2H class enum differs from H2C: FW_OFLD is 0x1 for C2H (not the H2C
   * 0x9). USR_TX_RPT_INFO arrives as cat=MAC, class=FW_OFLD(0x1), func=0x7. */
  if (cls == r::FWCMD_C2H_CL_FW_OFLD &&
      func == r::FWCMD_C2H_FUNC_USR_TX_RPT_INFO) {
    kestrel::KestrelTxReport rpt;
    if (kestrel::parse_usr_tx_rpt(payload + 8, len - 8, rpt)) {
      /* freerun_first_out is the HW TX-egress timestamp on the same clock the
       * RX parser reports (RxAtrib.tsfl) — the scheduled-TX air-departure time
       * 11ac/Jaguar could not expose. */
      _logger->info("Kestrel tx.report: macid={} egress_freerun=0x{:08x} "
                    "(in=0x{:08x} last_out=0x{:08x}) pend[BE/BK/VI/VO]={}/{}/{}/{}",
                    rpt.macid, rpt.freerun_first_out, rpt.freerun_first_in,
                    rpt.freerun_last_out, rpt.pending_1k[0], rpt.pending_1k[1],
                    rpt.pending_1k[2], rpt.pending_1k[3]);
    }
  } else if (cls == r::FWCMD_C2H_CL_TWT) {
    /* TWT C2H (content after the 8-byte fwcmd header). WAIT_ANNOUNCE: dword0 =
     * wait_case[3:0] | macid0[15:8] | macid1[23:16] | macid2[31:24].
     * TWT_NOTIFY_EVT: dword0 = type[7:0] | twt_id[10:8]; dword1/2 = TSF lo/hi —
     * the TSF-stamped notify instant (cross-check against ReadTsf). */
    const uint8_t *c = payload + 8;
    const uint32_t clen = len - 8;
    if (func == r::FWCMD_C2H_FUNC_WAIT_ANNOUNCE && clen >= 4) {
      const uint32_t d0 = kestrel::le32(c);
      _logger->info("Kestrel twt.wait_anno: wait_case={} macid0={} macid1={} "
                    "macid2={}",
                    d0 & 0xf, (d0 >> 8) & 0xff, (d0 >> 16) & 0xff,
                    (d0 >> 24) & 0xff);
    } else if (func == r::FWCMD_C2H_FUNC_TWT_NOTIFY_EVT && clen >= 12) {
      const uint32_t d0 = kestrel::le32(c);
      const uint64_t tsf = static_cast<uint64_t>(kestrel::le32(c + 4)) |
                           (static_cast<uint64_t>(kestrel::le32(c + 8)) << 32);
      _logger->info("Kestrel twt.notify: type={} twt_id={} tsf=0x{:016x}",
                    d0 & 0xff, (d0 >> 8) & 0x7, tsf);
    }
  }
}

devourer::TxCaps RtlKestrelDevice::GetTxCaps() {
  /* RTL8852B/C are 2T2R (halrf loops path A/B). HE MCS via radiotap; STBC/
   * LDPC/SGI supported. Max bandwidth is per-die (vendor bw_sup): the 8852C
   * does 160 MHz — on-air-validated at 5 GHz (SDR MCS7/160) — the 8852B tops
   * at 80 (rtl8852b_halinit.c). NOTE: 6 GHz 160 MHz TX does not radiate on
   * the C8852C (SDR-confirmed 0% duty vs 45% at 6G-80 / 40% at 5G-160); the
   * RF synth locks but the 6G+160 TX-enable path is an un-ported gap — 6 GHz
   * tops out at 80 MHz for TX in practice. */
  return devourer::tx_caps_for_chains(
      2, /*ldpc=*/true, /*sgi=*/true,
      /*bw_max_mhz=*/_variant == kestrel::ChipVariant::C8852C ? 160 : 80);
}

/* Effective BB power is clamped to [0, 23] dBm (=[0, 92] quarter-dB); the
 * 8852B PA saturates well below the s(9,2) field's nominal +63 dBm ceiling. */
static constexpr int16_t kKestrelTxMaxQdb = 23 * 4;
static constexpr int16_t kKestrelTxMinQdb = 0;

devourer::TxPowerCaps RtlKestrelDevice::GetTxPowerCaps() {
  devourer::TxPowerCaps c;
  c.supported = true;
  c.index_max = 0;      /* dBm-target model, not an index */
  c.step_qdb = 1;       /* s(9,2) resolution = 0.25 dB */
  c.step_measured = false;
  const int16_t base = _hal.txpwr_base_qdb();
  c.offset_min_qdb = static_cast<int16_t>(kKestrelTxMinQdb - base);
  c.offset_max_qdb = static_cast<int16_t>(kKestrelTxMaxQdb - base);
  c.rate_diffs = true;
  c.rate_diffs_hw_table = false; /* software send-time fold, not a TXAGC table */
  /* On-air (tests/txpwr_rate_diffs_onair.sh): 8852BU -7.0 dB, 8832CU -8.0 dB
   * for a -32 qdB MCS0 trim vs -8.0 nominal, 6M unmoved on both dies. */
  c.rate_diffs_measured = true;
  return c;
}

int RtlKestrelDevice::SetTxPowerOffsetQdb(int qdb) {
  /* Clamp so the effective power stays in the PA-valid dBm window, then apply
   * the offset (folded into the base at the current channel). Returns the
   * APPLIED qdB (may differ from the request after clamping). */
  const int16_t base = _hal.txpwr_base_qdb();
  int eff = base + qdb;
  if (eff < kKestrelTxMinQdb) eff = kKestrelTxMinQdb;
  if (eff > kKestrelTxMaxQdb) eff = kKestrelTxMaxQdb;
  const int16_t applied = static_cast<int16_t>(eff - base);
  _sess_pwr_qdb = applied; /* restore target for frames without a radiotap
                            * DBM_TX_POWER field (see send_packet) */
  _hal.set_txpwr_offset_qdb(applied);
  _logger->info("Kestrel: SetTxPowerOffsetQdb({}) -> applied {} qdB "
                "(effective {} dBm)",
                qdb, applied, eff / 4);
  return applied;
}

bool RtlKestrelDevice::SetTxPowerRateDiffs(
    const std::optional<devourer::TxRateDiffsQdb> &diffs) {
  /* No per-rate TXAGC table exists under the fixed-dBm BB model, so the table
   * is stored here and folded into the target per frame from the frame's own
   * rate (send_packet). One qdB is one step on this family, so the caller's
   * values are used verbatim. Publishing the entries before the enable flag
   * means send_packet never reads a half-written table. */
  const auto clamped = devourer::clamp_rate_diffs(diffs);
  if (!clamped) {
    _rate_diffs_on.store(false, std::memory_order_release);
    _logger->info("Kestrel: per-rate TX-power diffs cleared");
    return true;
  }
  _rate_diff_qdb[0].store(clamped->cck, std::memory_order_relaxed);
  _rate_diff_qdb[1].store(clamped->legacy, std::memory_order_relaxed);
  for (int i = 0; i < 8; ++i)
    _rate_diff_qdb[2 + i].store(clamped->mcs[i], std::memory_order_relaxed);
  _rate_diffs_on.store(true, std::memory_order_release);
  _logger->info("Kestrel: per-rate TX-power diffs set (cck {} legacy {} "
                "mcs0 {} mcs7 {} qdB, folded per frame into the fixed-dBm "
                "target)",
                clamped->cck, clamped->legacy, clamped->mcs[0],
                clamped->mcs[7]);
  return true;
}

/* The caller diff (qdB) for one MGN_* rate, or 0 when no table is configured.
 * HE and VHT rates carry no diff by contract — the table describes the CCK,
 * legacy and 1SS-HT ladder only. */
int RtlKestrelDevice::rate_diff_qdb_for(uint8_t mgn_rate) const {
  if (!_rate_diffs_on.load(std::memory_order_acquire))
    return 0;
  devourer::TxRateDiffsQdb d;
  d.cck = _rate_diff_qdb[0].load(std::memory_order_relaxed);
  d.legacy = _rate_diff_qdb[1].load(std::memory_order_relaxed);
  for (int i = 0; i < 8; ++i)
    d.mcs[i] = _rate_diff_qdb[2 + i].load(std::memory_order_relaxed);
  return devourer::rate_diff_qdb_for_rate(mgn_rate, d);
}

devourer::TxPowerState RtlKestrelDevice::GetTxPowerState() {
  devourer::TxPowerState s;
  s.valid = true;
  s.flat_index = -1; /* dBm model, no per-rate index */
  s.offset_qdb = _hal.txpwr_offset_qdb();
  s.offset_steps = s.offset_qdb; /* 1 step == 1 qdB here */
  s.saturated_low = _hal.txpwr_effective_qdb() <= kKestrelTxMinQdb;
  s.saturated_high = _hal.txpwr_effective_qdb() >= kKestrelTxMaxQdb;
  s.rate_diffs_custom = _rate_diffs_on.load(std::memory_order_acquire);
  return s;
}

uint64_t RtlKestrelDevice::ReadTsf() {
  namespace r = kestrel::reg;
  /* mac_get_tsf (twt.c) band-0 port-0. hi/lo/hi wrap guard against a low-32
   * rollover between the two reads (the vendor reads hi then lo; the guard is
   * the same robustness the Jaguar2/3 ReadTsf uses). */
  uint32_t hi = _device.rtw_read32(r::R_AX_TSFTR_HIGH_P0);
  uint32_t lo = _device.rtw_read32(r::R_AX_TSFTR_LOW_P0);
  const uint32_t hi2 = _device.rtw_read32(r::R_AX_TSFTR_HIGH_P0);
  if (hi2 != hi) {
    hi = hi2;
    lo = _device.rtw_read32(r::R_AX_TSFTR_LOW_P0);
  }
  return (static_cast<uint64_t>(hi) << 32) | lo;
}

bool RtlKestrelDevice::StartBeacon(const uint8_t *beacon, size_t len,
                                   int interval_tu) {
  if (!_tx_up) {
    _logger->error("Kestrel: StartBeacon before InitWrite");
    return false;
  }
  if (beacon == nullptr || len == 0) {
    _logger->error("Kestrel: StartBeacon empty beacon");
    return false;
  }
  const size_t rt = kestrel::beacon_radiotap_len(beacon, len);
  beacon += rt;
  len -= rt;
  const uint16_t iv = interval_tu > 0 ? static_cast<uint16_t>(interval_tu) : 100;
  /* OFDM 6M beacon (MAC_AX_OFDM6). bss_color 0 (no HE-BSS coloring). */
  const bool ok = _hal.start_beacon(beacon, static_cast<uint32_t>(len), iv,
                                    /*bss_color=*/0, kestrel::reg::MAC_AX_OFDM6);
  /* A failed update leaves any previously armed beacon running (the port
   * config is only rewritten on success), so keep its interval. */
  if (ok)
    _bcn_interval_tu = iv;
  return ok;
}

bool RtlKestrelDevice::UpdateBeaconPayload(const uint8_t *beacon, size_t len) {
  if (_bcn_interval_tu <= 0) {
    _logger->error("Kestrel: UpdateBeaconPayload without an active beacon");
    return false;
  }
  if (beacon == nullptr || len == 0)
    return false;
  const size_t rt = kestrel::beacon_radiotap_len(beacon, len);
  return _hal.update_beacon(beacon + rt, static_cast<uint32_t>(len - rt),
                            kestrel::reg::MAC_AX_OFDM6);
}

bool RtlKestrelDevice::StopBeacon() {
  if (_bcn_interval_tu <= 0)
    return false;
  if (!_hal.stop_beacon()) {
    _logger->error("Kestrel: StopBeacon register write failed");
    return false;
  }
  _bcn_interval_tu = 0;
  _logger->info("Kestrel: HW beacon stopped (BCNTX_EN off)");
  return true;
}

bool RtlKestrelDevice::SetBeaconBackoff(bool random) {
  if (!_tx_up) {
    _logger->error("Kestrel: SetBeaconBackoff before InitWrite");
    return false;
  }
  if (!_hal.set_beacon_backoff(random)) {
    _logger->error("Kestrel: SetBeaconBackoff({}) register write failed", random);
    return false;
  }
  _logger->info("Kestrel: beacon backoff {}", random
                    ? "random (EDCA CW 3..7, AIFS 25 us)"
                    : "OFF (fixed AIFS 25 us after TBTT)");
  return true;
}

bool RtlKestrelDevice::ReadTsfAndFreeRun(uint64_t &tsf, uint64_t &freerun) {
  namespace r = kestrel::reg;
  tsf = ReadTsf();
  uint32_t hi = _device.rtw_read32(r::R_AX_FREERUN_CNT_HIGH);
  uint32_t lo = _device.rtw_read32(r::R_AX_FREERUN_CNT_LOW);
  const uint32_t hi2 = _device.rtw_read32(r::R_AX_FREERUN_CNT_HIGH);
  if (hi2 != hi) {
    hi = hi2;
    lo = _device.rtw_read32(r::R_AX_FREERUN_CNT_LOW);
  }
  freerun = (static_cast<uint64_t>(hi) << 32) | lo;
  /* A dead device reads all-ones on both. */
  return !(hi == 0xFFFFFFFFu && lo == 0xFFFFFFFFu);
}

bool RtlKestrelDevice::WriteTsf(uint64_t tsf) {
  namespace r = kestrel::reg;
  if (_device.is_usb())
    return false; /* tsf_write_ok is PCIe-only (unmeasured over USB) */
  _device.rtw_write32(r::R_AX_TSFTR_LOW_P0, static_cast<uint32_t>(tsf));
  _device.rtw_write32(r::R_AX_TSFTR_HIGH_P0, static_cast<uint32_t>(tsf >> 32));
  /* The counter keeps running: accept a readback within the shared window
   * (devourer::kTsfWriteReadbackWindowUs semantics). A dead device reads
   * all-ones and fails this. */
  return ReadTsf() - tsf < 100000;
}

int32_t RtlKestrelDevice::PinBeaconTbtt(int32_t offset_us) {
  if (_bcn_interval_tu <= 0)
    return 0; /* no active beacon */
  const int64_t period_us = static_cast<int64_t>(_bcn_interval_tu) * 1024;
  const int64_t off =
      ((static_cast<int64_t>(offset_us) % period_us) + period_us) % period_us;
  if (off != 0) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      _logger->warn("PinBeaconTbtt(Kestrel): the AX TBTT is hardware-locked "
                    "to the TSF grid — nonzero offsets cannot hold; discipline "
                    "the TSF (WriteTsf) to steer the beacon");
    }
    return 0;
  }
  /* Offset 0 is the hardware's own state: the TBTT fires on the TSF grid with
   * no arm or re-derive needed. */
  return 0;
}

bool RtlKestrelDevice::SendTrigger(const devourer::TriggerConfig &cfg) {
  if (!_tx_up) {
    _logger->error("Kestrel: SendTrigger before InitWrite");
    return false;
  }
  /* F2P_TEST is an MP-only fw entry the shipped client fw silently drops (it
   * airs nothing). The default path host-builds a raw 802.11ax Basic Trigger and
   * injects it through the proven mgmt TX path — the same path StartBeacon-less
   * send_packet uses to actually put frames on the air. RA = broadcast unless
   * cfg.ra is set (a Basic Trigger addresses its users by AID12, so an
   * associated STA matches on its AID). TA MUST be the AP's BSSID — a station
   * rejects a Trigger whose TA is not the AP it associated to — so use cfg.ta;
   * fall back to the injection SA only when the caller left it unset. */
  if (!_cfg.debug.kestrel_trigger_f2p) {
    static const uint8_t kBcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const bool have_ta = cfg.ta != std::array<uint8_t, 6>{};
    const bool have_ra = cfg.ra != std::array<uint8_t, 6>{};
    const uint8_t *ta = have_ta ? cfg.ta.data() : kInjectSA;
    const uint8_t *ra = have_ra ? cfg.ra.data() : kBcast;
    /* FC+dur+RA+TA+common + 8 users x 6B (Basic) + pad marker(2) + padding(4). */
    uint8_t frame[2 + 2 + 6 + 6 + 8 + 8 * 6 + 2 + 4];
    size_t flen = devourer::build_basic_trigger(cfg, ra, ta, frame,
                                                 sizeof(frame));
    if (flen == 0) {
      _logger->error("Kestrel: SendTrigger build_basic_trigger failed");
      return false;
    }
    /* Trigger frames air non-HT (legacy OFDM 6M — the default TxMode). Prepend
     * the radiotap the send_packet contract expects, then the raw trigger. */
    devourer::TxMode m; /* Legacy 6M, 20 MHz */
    std::vector<uint8_t> pkt = devourer::build_stream_radiotap(m);
    pkt.insert(pkt.end(), frame, frame + flen);
    send_packet(pkt.data(), static_cast<uint32_t>(pkt.size()));
    _logger->info("Kestrel: SendTrigger injected Basic Trigger ({} B, {} users, "
                  "u0_aid={}) via mgmt ep",
                  flen, cfg.n_users == 0 ? 1 : cfg.n_users, cfg.users[0].aid12);
    return true;
  }
  return _hal.send_trigger(cfg);
}

bool RtlKestrelDevice::ConfigureTwt(const devourer::TwtConfig &cfg) {
  if (!_tx_up) {
    _logger->error("Kestrel: ConfigureTwt before InitWrite");
    return false;
  }
  return _hal.configure_twt(cfg);
}

bool RtlKestrelDevice::TeardownTwt(const devourer::TwtConfig &cfg) {
  if (!_tx_up)
    return false;
  return _hal.teardown_twt(cfg);
}

bool RtlKestrelDevice::TwtBindSta(const devourer::TwtStaAct &act) {
  if (!_tx_up) {
    _logger->error("Kestrel: TwtBindSta before InitWrite");
    return false;
  }
  return _hal.twt_bind_sta(act);
}

bool RtlKestrelDevice::ConfigureTwtOfdma(const devourer::TwtOfdmaConfig &cfg) {
  if (!_tx_up) {
    _logger->error("Kestrel: ConfigureTwtOfdma before InitWrite");
    return false;
  }
  return _hal.configure_twt_ofdma(cfg);
}

bool RtlKestrelDevice::ConfigureUlOfdma(const devourer::UlOfdmaConfig &cfg) {
  if (!_tx_up) {
    _logger->error("Kestrel: ConfigureUlOfdma before InitWrite");
    return false;
  }
  return _hal.configure_ul_ofdma(cfg);
}

bool RtlKestrelDevice::peer_slot_reserved(const char *who, uint8_t macid,
                                          uint8_t addr_cam_idx) const {
  if (addr_cam_idx >= kAddrCamEntries) {
    _logger->error("Kestrel: {} refused: ADDR_CAM entry {} is past the CAM's "
                   "last entry ({})", who, addr_cam_idx, kAddrCamEntries - 1);
    return true;
  }
  if (macid != ack_slot() && addr_cam_idx != ack_slot())
    return false;
  _logger->error("Kestrel: {} refused: macid {} / ADDR_CAM entry {} overlaps "
                 "the ACK responder's reserved macid {} / entry {}",
                 who, macid, addr_cam_idx, ack_slot(), ack_slot());
  return true;
}

bool RtlKestrelDevice::RegisterPeerSta(const uint8_t peer_mac[6], uint8_t macid,
                                       uint8_t addr_cam_idx) {
  if (!_tx_up) {
    _logger->error("Kestrel: RegisterPeerSta before InitWrite");
    return false;
  }
  if (peer_slot_reserved("RegisterPeerSta", macid, addr_cam_idx))
    return false;
  return _hal.register_peer_sta(peer_mac, macid, addr_cam_idx);
}

bool RtlKestrelDevice::RegisterBeamformee(const uint8_t peer_mac[6],
                                          uint8_t macid, uint8_t addr_cam_idx,
                                          const devourer::StaBfCaps &bf) {
  if (!_tx_up) {
    _logger->error("Kestrel: RegisterBeamformee before InitWrite");
    return false;
  }
  if (peer_slot_reserved("RegisterBeamformee", macid, addr_cam_idx))
    return false;
  /* The peer must exist as a fw role/ADDR_CAM entry first (same as a scheduled-
   * UL peer); then layer the CSI/bf params + hw sounding maps on top. */
  bool ok = _hal.register_peer_sta(peer_mac, macid, addr_cam_idx);
  ok = _hal.register_beamformee(macid, addr_cam_idx, bf) && ok;
  return ok;
}

bool RtlKestrelDevice::StartSounding(const devourer::SoundingConfig &cfg) {
  if (!_tx_up) {
    _logger->error("Kestrel: StartSounding before InitWrite");
    return false;
  }
  return _hal.start_sounding(cfg);
}

devourer::AdapterCaps RtlKestrelDevice::GetAdapterCaps() {
  devourer::AdapterCaps c;
  c.supported = true;
  c.generation = devourer::ChipGeneration::Kestrel;
  c.transport = _device.is_usb() ? "usb" : "pcie";
  c.tx = GetTxCaps();
  c.txpwr = GetTxPowerCaps();
  c.tx_chains = 2; /* 8852B/8852C are 2T2R */
  c.rx_chains = 2;
  c.per_chain_rssi = true; /* per-path RSSI from the PPDU-status physts header */
  /* No CLM: the G6 NHM rides the halbb env-monitor glue, not NhmReader, and
   * that glue keeps only the noise floor — the vendor engine's clm_ratio is
   * computed and discarded. No phydm FA/CCA/IGI monitor either. */
  c.busy_airtime_ok = false;
  c.rx_energy_ok = false;
  /* Hardware ARQ: SetAckResponder arms on both dies, verified by CAM read-back
   * -- the 8852B through a firmware-committed INFRA station entry
   * (HalKestrel::register_infra_sta), the 8852C through a host-written one
   * (HalKestrel::write_addr_cam_sta), its firmware ignoring the H2C. Both dies
   * are measured; the 8852C has answered in every measured session since the
   * bring-up takes the TX path selection from P-MAC
   * (kestrel_halbb_ctrl_tx_path). Any other variant does not inherit it. The retry knob IS wired
   * (WD DATA_TXCNT_LMT per frame, attempts-semantics folded to the N-retries
   * contract in send_packet; witness-measured on the 8832CU: limits {0,2} ->
   * modal {1,3} on-air copies exactly, limit 8 -> an 8/9 near-tie consistent
   * with ~90% witness capture of a 9-copy truth — obedient, no wedge). */
  c.tx_retry_limit_ok = true;
  c.ack_responder_ok = _variant == kestrel::ChipVariant::C8852B ||
                       _variant == kestrel::ChipVariant::C8852C;
  c.bw_mask = devourer::bw_mask_for_generation(c.generation);
  if (_variant == kestrel::ChipVariant::C8852C)
    c.bw_mask |= devourer::kBw160; /* 8852C-only (vendor bw_sup BW_CAP_160M) */
  /* Per-packet TX power: no WD-descriptor field exists on AX — a radiotap
   * DBM_TX_POWER dB-delta is honoured per frame by rewriting the fixed-dBm BB
   * target between frames (2 RMWs on value change, free while constant;
   * global, so a HW beacon airing between frames follows). Continuous
   * quarter-dB, clamped to the [0, 23] dBm PA window around the session
   * base. */
  c.per_packet_txpower = true;
  c.per_pkt_txpwr_steps = 0; /* continuous qdB, not a LUT */
  c.per_pkt_txpwr_step_qdb = 1;
  {
    const int16_t base = _hal.txpwr_base_qdb();
    c.per_pkt_txpwr_min_qdb = static_cast<int16_t>(kKestrelTxMinQdb - base);
    c.per_pkt_txpwr_max_qdb = static_cast<int16_t>(kKestrelTxMaxQdb - base);
  }
  c.per_pkt_txpwr_measured = true; /* on-air: both dies, LUT-mapped session
                                    * sweep 5/5 + radiotap cells 2/2
                                    * (tests/txpkt_pwr_ofset_onair.sh, ch36,
                                    * 14 dBm base, chip-RSSI ground) */
  c.narrowband_ok = true; /* 5/10 MHz BB small-BW (SDR-validated); FastSetBandwidth toggle */
  c.fastretune_ok = true; /* lean intra-band 20 MHz retune (FastRetune) */
  /* HE ER SU + DCM: both dies (AX_TXD_DATA_ER/_BW_ER/_DCM in the TX WD; RX
   * classifies via the descriptor ppdu_type nibble). */
  c.he_er_su_ok = true;
  /* 802.11ax scheduled UL: HE Trigger (F2P) + UL_FIXINFO scheduler + the TWT
   * agreement surface — the fw command surface both dies expose. */
  c.trigger_ul_ok = true;
  c.twt_ok = true;
  /* HE sounding (NDPA/NDP/BFRP -> report HE TB PPDU): the production trigger
   * path armed in InitWrite (init_sounding) + StartSounding / RegisterBeamformee. */
  c.sounding_ok = true;
  c.hw_rx_timestamp = true;     /* rx freerun_cnt -> RxAtrib.tsfl */
  /* The AX beacon engine (StartBeacon) airs a HW-timed beacon with the live TSF
   * inserted by the MAC at TX — on-air validated on the 8852BU. */
  c.hw_beacon_txtsf = true;
  /* Measured on the 8852C die only (an 8832CU: injected 0x50/0x80 stamped,
   * 35 µs spread); the 8852B is unmeasured and stays false. */
  c.hw_injected_mgmt_txtsf = _variant == kestrel::ChipVariant::C8852C;
  /* WriteTsf: the bare port-0 TSF pair is writable over PCIe (bench, RTL8852CE:
   * a read-add-write moved TSF vs FREERUN by the requested step to within the
   * read latency). USB is unmeasured, so it stays refused there. */
  c.tsf_write_ok = !_device.is_usb();
  /* ...and the AX TBTT is hardware-locked to that TSF: a WriteTsf moves an
   * active beacon's TBTT with it (on-air, tests/kestrel_tbtt_probe.cpp). */
  c.tbtt_follows_tsf = !_device.is_usb();
  /* The beacon-queue EDCA is a plain MAC register on both buses. */
  c.beacon_backoff_ctl = true;
  c.xtal_cap_default = _efuse.xtal_cap; /* efuse crystal-cap (no runtime trim wired) */
  devourer::set_standard_freq_ranges(c);

  if (_variant == kestrel::ChipVariant::C8852C) {
    c.chip_name = "RTL8852C";
    c.marketing_names = "RTL8852CU/RTL8832CU";
    c.chip_id = 0x52; /* R_AX_SYS_CHIPINFO die-id */
    c.variant = "C8852C";
  } else {
    c.chip_name = "RTL8852B";
    c.marketing_names = "RTL8852BU/RTL8832BU";
    c.chip_id = 0x51;
    c.variant = "C8852B";
  }
  return c;
}

bool RtlKestrelDevice::send_packet(const uint8_t *packet, size_t length) {
  if (!_tx_up) {
    _logger->error("Kestrel: send_packet before InitWrite (TX not up)");
    return false;
  }
  /* devourer convention: packet = [radiotap header][802.11 MPDU]. Strip the
   * radiotap; the AX descriptor carries the TX parameters instead. */
  const uint16_t rlen = devourer::radiotap_hdr_len(packet, length);
  if (rlen == 0 || static_cast<size_t>(rlen) >= length) {
    _logger->error("Kestrel: send_packet bad radiotap (len={}, rtap={})",
                   length, rlen);
    return false;
  }
  const uint8_t *frame = packet + rlen;
  const uint32_t flen = static_cast<uint32_t>(length - rlen);

  /* Radiotap-driven rate/BW: read RATE / MCS / VHT fields into a devourer MGN_*
   * rate + BW + SGI + LDPC/STBC, then map to the AX descriptor encoding. A
   * rate-less frame stays at 6M OFDM. HE rates land in M5. */
  uint8_t mgn = MGN_6M;
  bool he = false; /* HE rate set directly on tr.rate (no MGN_HE code) */
  bool rate_from_radiotap = false; /* a per-packet radiotap rate overrides the
                                    * SetTxMode default */
  int pkt_pwr_db = INT_MIN; /* radiotap DBM_TX_POWER dB-delta vs the session
                             * base; INT_MIN = field absent (session offset) */
  kestrel::TxRate tr{}; /* defaults: 6M, 20MHz, LGI */
  auto *rth = reinterpret_cast<struct ieee80211_radiotap_header *>(
      const_cast<uint8_t *>(packet));
  struct ieee80211_radiotap_iterator it;
  if (ieee80211_radiotap_iterator_init(&it, rth, rlen, nullptr) == 0) {
    while (ieee80211_radiotap_iterator_next(&it) == 0) {
      switch (it.this_arg_index) {
      case IEEE80211_RADIOTAP_RATE:
        mgn = *it.this_arg;
        rate_from_radiotap = true;
        break;
      case IEEE80211_RADIOTAP_DBM_TX_POWER:
        /* Per-packet TX power: a signed dB delta vs the session base, applied
         * as a fixed-dBm BB rewrite before this frame airs (see below). */
        pkt_pwr_db = *reinterpret_cast<const int8_t *>(it.this_arg);
        break;
      case IEEE80211_RADIOTAP_MCS: {
        rate_from_radiotap = true;
        uint8_t flags = it.this_arg[1];
        if ((flags & IEEE80211_RADIOTAP_MCS_BW_MASK) ==
            IEEE80211_RADIOTAP_MCS_BW_40)
          tr.bw = 1;
        if (flags & 0x04)
          tr.gi_ltf = 1; /* SGI */
        if (it.this_arg[0] & IEEE80211_RADIOTAP_MCS_HAVE_MCS)
          mgn = static_cast<uint8_t>(MGN_MCS0 + it.this_arg[2]);
      } break;
      case IEEE80211_RADIOTAP_VHT: {
        rate_from_radiotap = true;
        uint8_t known = it.this_arg[0], flags = it.this_arg[2];
        if ((known & 0x04) && (flags & 0x04))
          tr.gi_ltf = 1;
        if ((known & 0x01) && (flags & 0x01))
          tr.stbc = true;
        if (known & 0x40) {
          uint8_t bw = it.this_arg[3] & 0x1f;
          tr.bw = (bw >= 4) ? 2 : (bw >= 1) ? 1 : 0;
        }
        if (it.this_arg[8] & 0x01)
          tr.ldpc = true;
        unsigned mcs = (it.this_arg[4] >> 4) & 0xf, nss = it.this_arg[4] & 0xf;
        if (nss >= 1 && nss <= 4 && mcs <= 9)
          mgn = static_cast<uint8_t>(MGN_VHT1SS_MCS0 + (nss - 1) * 10 + mcs);
      } break;
      case IEEE80211_RADIOTAP_HE: {
        rate_from_radiotap = true;
        /* 802.11ax HE: six LE u16 words data1..data6. Read MCS/coding/STBC
         * (data3), BW+GI+LTF (data5) and NSTS (data6); map to the AX rate
         * (0x180 | (nss-1)<<4 | mcs) and the 3-bit GI/LTF code. */
        auto rd16 = [&](int w) -> uint16_t {
          return static_cast<uint16_t>(it.this_arg[w * 2] |
                                       (it.this_arg[w * 2 + 1] << 8));
        };
        const uint16_t d1 = rd16(0), d3 = rd16(2), d5 = rd16(4), d6 = rd16(5);
        unsigned mcs = (d3 & IEEE80211_RADIOTAP_HE_DATA3_DATA_MCS) >> 8;
        unsigned nss = d6 & IEEE80211_RADIOTAP_HE_DATA6_NSTS;
        if (nss < 1) nss = 1;
        if (nss > 4) nss = 4;
        if (d3 & IEEE80211_RADIOTAP_HE_DATA3_CODING) tr.ldpc = true;
        if (d3 & IEEE80211_RADIOTAP_HE_DATA3_STBC) tr.stbc = true;
        const unsigned bw = d5 & IEEE80211_RADIOTAP_HE_DATA5_DATA_BW_RU_ALLOC;
        tr.bw = static_cast<uint8_t>(bw > 2 ? 2 : bw); /* 0=20 1=40 2=80 */
        /* HE ER SU (extended range): FORMAT=EXT_SU selects the ER SU PPDU
         * (AX_TXD_DATA_ER); a BW_RU_ALLOC of 106-tone picks the upper-bandwidth
         * ER variant (AX_TXD_DATA_BW_ER). DCM (data3 bit 12) stacks on SU or
         * ER SU. Out-of-spec combos are clamped with one W line rather than
         * handed to the MAC — an unresolvable rate word stalls the scheduler
         * and NAKs the bulk-OUT. */
        if ((d1 & IEEE80211_RADIOTAP_HE_DATA1_FORMAT_MASK) ==
            IEEE80211_RADIOTAP_HE_DATA1_FORMAT_EXT_SU) {
          tr.er = true;
          tr.er_106 = (bw == IEEE80211_RADIOTAP_HE_DATA5_RU_106);
          tr.bw = 0; /* ER SU is a 20 MHz-only format */
          const unsigned mcs_max = tr.er_106 ? 0 : 2; /* 242-tone: MCS0-2 */
          if (nss > 1 || mcs > mcs_max) {
            _logger->warn("Kestrel HE ER SU clamp: nss {}->1 mcs {}->{} ({}-tone)",
                          nss, mcs, mcs > mcs_max ? mcs_max : mcs,
                          tr.er_106 ? 106 : 242);
            nss = 1;
            if (mcs > mcs_max)
              mcs = mcs_max;
          }
        }
        if (d3 & IEEE80211_RADIOTAP_HE_DATA3_DATA_DCM) {
          /* DCM pairs with MCS 0/1/3/4 (0/1 under ER SU) and excludes STBC. */
          const bool dcm_mcs_ok =
              tr.er ? (mcs <= 1) : (mcs <= 1 || mcs == 3 || mcs == 4);
          if (!dcm_mcs_ok) {
            _logger->warn("Kestrel HE DCM dropped: mcs {} not DCM-capable", mcs);
          } else {
            tr.dcm = true;
            if (tr.stbc) {
              _logger->warn("Kestrel HE DCM excludes STBC: dropping STBC");
              tr.stbc = false;
            }
          }
        }
        if (mcs <= 11) {
          tr.rate = static_cast<uint16_t>(0x180 + (nss - 1) * 16 + mcs);
          he = true;
        }
        const unsigned gi =
            (d5 & IEEE80211_RADIOTAP_HE_DATA5_GI) >>
            IEEE80211_RADIOTAP_HE_DATA5_GI_SHIFT;
        const unsigned ltf =
            (d5 & IEEE80211_RADIOTAP_HE_DATA5_LTF_SIZE) >>
            IEEE80211_RADIOTAP_HE_DATA5_LTF_SIZE_SHIFT;
        /* radiotap (GI,LTF) -> enum rtw_gi_ltf 3-bit code. GI 0=0.8 1=1.6 2=3.2;
         * LTF 1=1x 2=2x 3=4x. Defaults to 2xLTF+0.8us (code 3). */
        uint8_t code = 3;
        if (ltf == 3) code = (gi == 2) ? 0 : 1;        /* 4x: 3.2->0, 0.8->1 */
        else if (ltf == 1) code = (gi == 1) ? 4 : 5;   /* 1x: 1.6->4, 0.8->5 */
        else code = (gi == 1) ? 2 : 3;                 /* 2x: 1.6->2, 0.8->3 */
        tr.gi_ltf = code;
      } break;
      default:
        break;
      }
    }
  }
  /* No per-packet radiotap rate -> apply the SetTxMode default (DEVOURER_TX_RATE)
   * so a rate-less frame (the demo beacon) airs at the requested rate/BW rather
   * than the 6M/20MHz fallback. Mirrors the Jaguar path. */
  if (!rate_from_radiotap && !he && _tx_mode_default.has_value()) {
    const devourer::TxMode &m = *_tx_mode_default;
    if (m.mode == devourer::TxMode::Mode::HE) {
      /* HE expressed natively (tx_mode_to_params has no HE mapping — it would
       * silently fall back to VHT and the frame would air as a VHT_SU PPDU,
       * bench-caught via the RX ppdu_type nibble). ER/DCM limits were already
       * clamped at parse time; a programmatic SetTxMode is clamped here the
       * same way. */
      unsigned nss = m.he_nss < 1 ? 1 : (m.he_nss > 4 ? 4 : m.he_nss);
      unsigned mcs = m.he_mcs <= 11 ? m.he_mcs : 0;
      tr.bw = m.bw_mhz >= 160 ? 3 : m.bw_mhz >= 80 ? 2 : m.bw_mhz >= 40 ? 1 : 0;
      tr.gi_ltf = m.he_gi_ltf & 0x7;
      tr.ldpc = m.ldpc;
      tr.stbc = m.stbc;
      if (m.he_er) {
        tr.er = true;
        tr.er_106 = (m.he_er == 2);
        tr.bw = 0;
        nss = 1;
        const unsigned mcs_max = tr.er_106 ? 0 : 2;
        if (mcs > mcs_max)
          mcs = mcs_max;
      }
      if (m.he_dcm && (mcs <= 1 || (!m.he_er && (mcs == 3 || mcs == 4)))) {
        tr.dcm = true;
        tr.stbc = false; /* DCM excludes STBC */
      }
      tr.rate = static_cast<uint16_t>(0x180 + (nss - 1) * 16 + mcs);
      he = true;
    } else {
      const devourer::TxParams tp = devourer::tx_mode_to_params(m);
      mgn = tp.fixed_rate;
      tr.bw = tp.bwidth == CHANNEL_WIDTH_40   ? 1
              : tp.bwidth == CHANNEL_WIDTH_80 ? 2
                                              : 0; /* narrowband -> DATA_BW 20 */
      tr.gi_ltf = tp.sgi ? 1 : 0;
      tr.ldpc = tp.ldpc;
      tr.stbc = tp.stbc;
    }
  }
  if (!he)
    tr.rate = kestrel::mgn_to_ax_rate(mgn);
  /* Per-packet TX power: the AX WD descriptor has no power field, but the
   * fixed-dBm BB target is a 2-RMW rewrite — reprogram it between frames when
   * the requested level changes (free while it stays constant), and restore
   * the session offset for a frame without the field. Global, like the J1
   * BB-swing lever: a HW beacon airing between frames follows the last-written
   * level. Clamped to the same PA-valid window as SetTxPowerOffsetQdb.
   *
   * A SetTxPowerRateDiffs table rides the same rewrite: this family has no
   * per-rate TXAGC table, so the diff for THIS frame's rate is what shapes it.
   * A fixed-rate stream therefore still writes once and then costs nothing; an
   * alternating-rate stream pays the rewrite at each change. A radiotap
   * DBM_TX_POWER field is an absolute per-frame level and still wins outright,
   * so a caller can steer a single frame out of the table's shape. */
  {
    const int16_t base = _hal.txpwr_base_qdb();
    int eff;
    if (pkt_pwr_db != INT_MIN)
      eff = base + pkt_pwr_db * 4;
    else
      eff = base + _sess_pwr_qdb + (he ? 0 : rate_diff_qdb_for(mgn));
    if (eff < kKestrelTxMinQdb) eff = kKestrelTxMinQdb;
    if (eff > kKestrelTxMaxQdb) eff = kKestrelTxMaxQdb;
    const int16_t target = static_cast<int16_t>(eff - base);
    if (target != _hal.txpwr_offset_qdb())
      _hal.set_txpwr_offset_qdb(target);
  }
  /* Route by 802.11 frame type: data frames ride the AC0 queue (BULKOUTID3) so
   * they exercise the data power-by-rate path; mgmt/beacon uses the MG0 queue
   * (BULKOUTID0). Falls back to the mgmt ep if the data ep was not resolved. */
  const bool is_data = kestrel::frame_is_data(frame, flen);
  uint8_t ep = _tx_mgmt_q;
  const bool use_data_q = is_data && _tx_data_ok;
  const bool stf = _device.is_usb(); /* USB store-and-forward descriptor bit */
  /* The 8852C data/mgmt TX descriptor is the 32-byte wd_body_t_v1; the 8852B is
   * the 24-byte wd_body_t. */
  const uint32_t wd_len = (_variant == kestrel::ChipVariant::C8852C)
                              ? kestrel::WD_BODY_LEN_V1
                              : kestrel::WD_BODY_LEN;
  /* Per-frame retry limit (DEVOURER_TX_RETRY_LIMIT, default 0 = single-shot,
   * same contract as the 11ac descriptor families): the AX WD carries it as
   * wd_info dword1 DATA_TXCNT_LMT with SEL, overriding the per-MACID CCTRL
   * default. The field counts ATTEMPTS, not retries — measured on the
   * 8832CU (tests/kestrel_retry_witness.sh: limit-value 2 -> modal 2 on-air
   * copies, 8 -> 8, where the J3 retries-field gives N+1), so the knob folds
   * +1 here to keep N-means-N-retries across generations. Value 0 is
   * hardware-clamped to one attempt (336/336 frames aired exactly once), so
   * the explicit 1 below is belt-and-braces, not a behavior change. NB the
   * vendor's hal_sta.c writes its rty_lmt verbatim into the CCTRL twin of
   * this field — its "retry limit" is off-by-one against 11ac by the same
   * measurement. */
  const int rl = _cfg.tx.retry_limit < 0    ? 0
                 : _cfg.tx.retry_limit > 62 ? 62
                                            : _cfg.tx.retry_limit;
  const int txcnt = rl + 1;
  auto buf = use_data_q
                 ? kestrel::build_data_txdesc(frame, flen, tr, 0,
                                              _tx_seq++ & 0xfff, wd_len, txcnt,
                                              stf)
                 : kestrel::build_mgnt_txdesc(frame, flen, tr, 0,
                                              _tx_seq++ & 0xfff, wd_len, txcnt,
                                              stf);
  if (use_data_q)
    ep = _tx_data_q;
  int rc = _device.bulk_send_data_sync_ep(ep, buf.data(),
                                     static_cast<int>(buf.size()), 1000);
  if (rc < 0 || static_cast<size_t>(rc) != buf.size()) {
    _logger->error("Kestrel: send_packet {} 0x{:02x} failed (rc={}, wanted {})",
                   _device.is_usb() ? "bulk-OUT ep" : "PCIe dma-ch", ep, rc,
                   buf.size());
    return false;
  }
  return true;
}
