# src/jaguar2/ — Jaguar2 (11ac gen2) working context

Deep per-generation facts for this subtree, loaded alongside the root
CLAUDE.md. Chips: RTL8822BU / RTL8812BU (chip-id `0x0a`) and RTL8811CU /
RTL8821CU (chip 8821C, chip-id `0x09`); the RTL8821CE and RTL8822BE (PCIe)
ride this same HAL through `PcieTransport` (see **PCIe** below).

## HAL layout

Shared core (`RtlJaguar2Device`, `HalJaguar2`, `HalmacJaguar2Fw`/`MacInit`,
`FrameParserJaguar2.h`) + per-variant strategy interfaces selected by
`ChipVariant`: `Jaguar2PhyTables` → `Phy8822bTables`/`Phy8821cTables`,
`Jaguar2Calibration` → `Halrf8822b`/`Halrf8821c`. Every strategy seam
defaults to `C8822B`, so the 8822B path stays byte-identical when the 8821C
variant is compiled out. A hybrid generation: HalMAC FW download / MAC init /
power sequencing like Jaguar3, phydm `check_positive` register tables like
Jaguar1 (shared `PhyTableLoader`).

## Chip facts

- **PCIe (RTL8821CE, RTL8822BE)**: both dies ride `PcieDma88xx` unchanged
  (the 8822B's ring register map and BD geometry are the 8821C's); the port
  is HAL gates on `is_usb()`, with rtw88 v6.12 `rtw8821c.c`/`rtw8822b.c`/
  `pci.c` as the reference. Shared: `hci_setup()` per bring-up attempt before
  `pre_init_system_cfg` (the power sequence clears `0x300/0x301`), `0x74[8]`
  instead of the USB-page `0xFE5B` write, no `init_usb_cfg`, MGQ → EXQ with
  the extra-queue pages the die's PCIe page table gives it (8821CE 14,
  8822BE 64), the `PFM_WOWL` poll-retry, the EFUSE MAC at logical `0xD0`
  (`rtw8821ce_efuse` == `rtw8822be_efuse`; USB keeps it at `0x107`).
  Per-die: `kPwrOn/Off8821cPcie` vs `kPwrOn/Off8822bPcie` (the 8822B keeps
  its cut-C `0x10A8..AA` and `0x29/0x24/0xAF` tail, drops the USB `0x20[0]`
  + 1 ms, `0x00[5]`, `0xFF0A/B`, `0xFF1A`, `0x10C3` rows), and the
  interface-PHY MDIO table (`pcie_phy_cfg(cut)`): the 8821C's one
  cut-independent write, the 8822B's twenty cut-C rows (a cut-D unit, the
  lab's HP module, writes none). The completion-timeout disable is
  8821CE-only (rtw88), left on for the 8822BE.
  Teardown on PCIe runs `pcie_quiesce` (`Stop()` and the destructor) —
  the card-disable sequence is what stops the RX DMA engine; the why is at
  the function. The 8822B's interface-PHY MDIO rows are cut-C-gated and run
  before the first power-on (the cut reads on the unpowered MAC).
  Measured 8822BE (one HP `103c:831b` module, cut D, j6412-1) vs an
  RTL8852CE on the same host over PCIe as the witness, 6M, 10,000
  frames/cell (`tests/pcie_8822ce_onair.sh --witness-bdf`): ch36 witness→BE
  94.0%, BE→witness 99.8%, hop 36/40/44 with the witness on each channel
  33.4 / 33.4 / 32.9%; ch6 78.2% / 97.0% (repeat 79.0% / 96.6%), hop
  1/6/11 31.6 / 32.2 / 32.6% (repeat 31.8 / 32.4 / 32.6%).
  `tests/pcie_rx_smoke.py` 1395/938 ambient beacons on ch6/ch36, 0 CRC
  fails; 0 AER errors on this card. One module, one witness, one rate: the
  BE's own receive side is the weaker leg (94% on a quiet ch36 against the
  8822CE's 99% in the same harness shape, 78% on a busy ch6) — an antenna
  or module figure as much as a chip one, unmeasured beyond this pair — and
  the 8821CE was not re-run after the teardown change (its host was off the
  network).
- **5/10 MHz narrowband on both variants**: a baseband ADC/DAC re-clock
  packed into BB `0x8ac`; the RF stays in 20 MHz mode; applied as an
  end-of-bring-up retune. The 8822B RF synth only reliably re-latches on a
  change of RF18's *channel byte*, so any write that keeps the byte
  (narrowband, or a width change on the same centre channel such as
  40@34 -> 20@36) writes RF18 twice — same-byte rewrites are not reliably
  applied, even with new BW bits; see the RF18 edge in `set_channel_bw`,
  `docs/narrowband.md` and `tests/width_relatch_rxcheck.cpp`.
  `set_channel_bw` also clears RF18 bit 15 (the LCK trigger) from its read:
  after `do_lck` the read can still show it, and writing it back kicks a
  stray LC calibration; `fast_retune` clears it from its compose cache for
  the same reason. `fast_set_bandwidth` edges RF18 in both directions, and
  its cached RF18 / centre channel follow a software `fast_retune` hop (a
  firmware hop invalidates them) — `tests/fast_bw_after_hop_rxcheck.cpp`.
  The 8822B narrowband entry has **no BB reset** (the vendor routine has
  none): one placed after the RF18 edge undoes the re-latch in most switches
  (RX sees no in-band power, TX airs nothing decodable, every register reads
  back right), and with none the SDR-measured TX lobe is unchanged — table
  in `docs/narrowband.md`, check with `tests/nb_toggle_rxcheck.cpp`. The
  8821C path still resets after its RF18 write; on the one configuration
  measured (an RTL8821CE, 2.4 GHz, direct bring-up) reset last / first /
  absent all decode every bring-up. A runtime switch, 5 GHz and the USB
  8811CU/8821CU are untested.
- **A band change through `set_channel_bw` (the pure tune) needs two
  per-band writes the bring-up used to own.** `coex_wlan_only`'s antenna
  switch (8822B `0xcbc[9:8]`, 8821C `0xcb4[29:28]`) was set once for the
  bring-up band, and the 8822B's RF18 5G band bits (16, 8) were only kept
  from the read, which a 2.4G write had cleared. One 8812BU (T4U, USB 3),
  `tests/band_change_rxcheck.cpp` (beacons after `SetMonitorChannel`, 2
  runs each): brought up on 1 and set to 36, master decoded 0 frames in 8 s
  (RF18 0x00c24); brought up on 36 and set to 1, the ch-1 AP's beacons read
  RSSI 61.6 against 75.3 after a ch-1 bring-up. With `coex_switch_antenna`
  re-applied on a band change and RF18's band bits written, 75.3-75.5, and
  on 36 RSSI at the ch-36 bring-up's. Raw IQ (fixed IGI 0x30, CCA off,
  median of the 10th-percentile PSD, DC excluded), opened on ch 13 vs 116,
  measured on 13 / 116: before 69.4 / 62.8 vs 62.9 / 45.1, after
  69.3-69.7 / 44.9-45.2 vs 69.5-69.7 / 44.9-45.2. The firmware cross-band
  hop (`fastretune_fw=2`) left the switch on the old band too (36 -> 1:
  RSSI 61.8); `fast_retune` re-applies it after the H2C (75.1-75.3).
  Against it: the IQK is the bring-up band's. On 36 after a ch-1 bring-up
  the strong AP's beacon EVM (raw phy-status byte) reads -54.9..-56.0
  against -58.2..-58.6 for a ch-36 bring-up (sw and fw paths alike), SNR A
  median 52.3 (50.4-63.8) against 60.2 (56.0-62.8), while same-band
  retunes (44 -> 36, 149 -> 36) read EVM -58.3..-58.9. Re-running
  `iqk_trigger` + `config_trx_mode` on the band change in `SetMonitorChannel`
  (~44 ms) gave EVM -58.5..-58.8 and SNR A 58-65, but with RX running it left RX deaf (0 frames
  in 8 s) in 4 of 7 changes into 2.4 GHz (0 of 5 without it; 0 of 7 into
  5 GHz), so it is not done. LCK: the CFO tail matched the bring-up's (37.0)
  in every case. The 8821C half is unmeasured.
- **8822B: the CCK block follows the band only through the 5/10 MHz branch.**
  `set_channel_bw` writes the CCK trio (`0x808[28]`, `0x454[7]`, `0xa80[18]`)
  and the CCA mask (`0x814[15:10]`) in its narrowband branch only, so a 5G
  5/10 MHz tune turned CCK off and a later 20 MHz change to 2.4G kept it
  off. One 8812BU (`tests/band_change_rxcheck.cpp 36 36/5 1`, and `36/5 1`,
  2 runs each): 0 CCK frames and no beacons on ch 1 from two CCK-beaconing
  APs, against 153-199 CCK frames and both APs for `36 1`, `1 1` and, with
  the fix, the narrowband cells (also `36 36/10 1`). 2.4G at 20/40/80 now
  writes the values a 2.4G bring-up leaves (`0x808[28]` 1, `0x454[7]` 0,
  `0x814` 15); the 2.4G narrowband branch also resets `0x814` to 15 (a 5G
  narrowband tune left 34 there; 5 MHz frames from an 8812CU on ch 1 were
  received at 88-98/s of 100 either way). Against it: `0xa80[18]` (BB CCK
  check) is left at the bring-up's 1, where the vendor writes 0; CCK
  receives with it. Not measured: 40 MHz on 2.4G, the `FastRetune` and
  `fast_bw` paths into this state, TX after it. The 8821C writes its CCK
  block at every width (`set_channel_bw_8821c`).
- 5 MHz at 5 GHz is CFO-limited: subcarrier spacing shrinks 4× and a
  far-offset TX/RX crystal pair syncs bimodally per bring-up — at 2.4 GHz
  the same pair is stable (`tests/narrowband_cross_rx.sh` header).
- Per-rate bandwidth-aware efuse TX power clamped to generated `txpwr_lmt`
  tables (narrowband folds to the 20 MHz column).
- Golden-init replay (`DEVOURER_REPLAY_WSEQ`, a captured kernel write stream
  applied verbatim at the end of Init) is the debugging lever that found the
  RF18-edge bug.
- The TXAGC block is write-only, so `GetTxPowerState` reports the software
  shadow (`hw_readback=false`).
- **Every 5G central channel gets a defined AGC table, fc and (8822B) RF
  0xBE** (`agc_table_5g` / `cfo_fc_5g` / `rf_be_for_8822b`, full and fast
  paths). Gap 65..99: AGC table 1, 2 from central 80 on the 8822B (1
  through 99 on the 8821C), fc 0x453, RF 0xBE from the vendor's 12-channel
  cycle. One 8812BU, 40 MHz, fixed gain: the floor at 5350 / 5450 MHz
  spreads 0.4 / 0.7 dB by predecessor, against 0.8 dB for an in-table
  control (5310): unresolved, not zero. The filled RF 0xBE values are
  untested (a stale one showed nothing below ~1.5 dB). On a second
  8812BU-class unit the full path's canary registers at four filled
  targets (20/40 MHz) match across two predecessors each. Full-vs-fast
  canary parity (RX-only) holds across the gap at 20/40 MHz on both units
  and at 80 MHz on the second. `fast_retune` keeps the 20 MHz DFS CCA
  tweak in `0x838[7:4]` in step (write-on-change, same cache family) and
  clears a notch / CSI mask / dsde CCA tweak that a full set's
  `spur_calibration` or the `DEVOURER_RX_NBI` / `_CSI_MASK` knobs armed —
  it never arms one, so a spur channel reached by a fast hop runs
  un-notched until the next full set (8822BU: 83 dwells at 20 MHz over
  36..165 incl. 52/64/100/117/144 and 66 at 40 MHz with zero fast-vs-full
  differences; the knob-armed registers 0x874/0x87c/0x880 and 0xc20/0xe20
  [28] read clear on the hop target; on a day the PSD at 5760 MHz crossed
  threshold, the full path armed the dsde CCA tweak in `0x82c` on every
  40 MHz set at ch153 and a fast hop onto 153 carried none, 10/10 dwells —
  the asymmetry above, measured). A firmware hop
  invalidates these write-on-change caches, same-band hops included. The
  firmware also writes its own `0x838` CCA word during the switch (on ch52
  at 20 MHz `0x86666341`, where the vendor driver and the full path land
  `0x86666351`), so the fw hop re-applies the DFS nibble 1 ms after the
  H2C: written straight after it the host's word loses to the firmware's,
  at 1 ms it holds (8822BU, 36 -> 52, 3/3 at 1, 2 and 3 ms; `0x82c` /
  `0x830` the firmware leaves alone). Host-side cost only, dead air is
  the firmware's. The 8821C is untested.
- **Firmware channel switch** (H2C 0x1D `SINGLE_CHANNELSWITCH_V2`,
  `fw_channel_switch` + the `fastretune_fw` knob; both Jaguar2 dies — the
  path is variant-generic, 8822B on-air-validated, 8821C code-covered
  pending hardware): the fw executes the whole
  retune in ~1–2 ms and reports C2H `CUR_CHANNEL`. Never poll RF18 *during*
  the switch — the PI reads contend with the firmware's RF-bus writes and
  triple the on-air dark time; confirm the previous switch at the next hop
  instead (`fw_switch_confirm`). Classic 8-byte H2Cs ride the HMEBOX
  mailboxes (0x1d0/0x1f0 + 0x1cc busy bits), distinct from MacInit's 32-byte
  h2c-pkt queue.
- **The whole MAC must be enabled before the LLT init** (`MAC_TRX_ENABLE =
  0xFF`, halmac's value for both 8822B and 8821C; this port had the DMA-only
  `0x0F`). The same defect and fix as Jaguar3 (`src/jaguar3/CLAUDE.md`, where
  `0x1F` - the DMA bits + PROTOCOL_EN - was enough on the 8822C; not
  bisected here). On an 8812BU (`rsvd_boundary` 1938 too): with `0x0F`, 4000
  frames injected with a beacon armed overwrote page 1938 and latched
  `TXDMA_STATUS` `0x10` then `0x15` (bits not decoded; the TBTT trigger was
  bisected on the 8822C only) at 358 frames, then every bulk-OUT timed out;
  with `0xFF`, 4000/4000 clean and `LLT[1937] = 0` by the end of the run.
  The 8821C and the PCIe 8821CE ride the same constant and are unverified.
- **Runtime threads must survive a failed register read** (the guards: the
  DIG / thermal-track loops in `RtlJaguar2Device.cpp`). Before them, an
  uncaught `rtw_read: iostream error` in the DIG thread terminated an 8812BU AP
  mid-way through a 14-20 Mbit/s uplink, and the guard has fired about once
  per throughput ladder since - it is a recurring event, not a one-off.
  Measured on the caller side too: under a 4+4 Mbit/s 8812BU AP soak about
  one control read a minute failed while the chip worked on, and an unguarded
  `GetTxDmaStatus` poll killed that AP at minute 9. The poller contract is at
  `IRtlRadio::GetTxDmaStatus`.
- **Under co-channel saturation, a failed 8812BU register read is the device
  stalling the request.** One 8812BU at USB 3, ch 149 HT40+, an 8812EU 50 cm
  away injecting MCS1/40 at saturation (-10 dB offset, ~1.8k frames/s, CLM
  busy ~83%): every failure is `LIBUSB_ERROR_PIPE` in ~100 µs - no
  timeouts, no reads slower than 5 ms - on every address sampled (MAC
  0x0100, BB config 0x9a4/0xa2c/0xb58/0xc50, BB report 0xf08/0xf48, the RF
  window 0x2908). With DIG plus a 1 s busy window and thermal poll that is
  1-6 failures per 90 s run; adding a 5 ms busy window and 50 ms thermal
  poll, 23-26 per 60 s. An immediate re-read, from a throwaway probe patch that is
  not in the tree, succeeded 6/6 in one 90 s run. Nothing retries: neither
  `UsbTransport::ctrl_read` nor, by default, the vendor driver
  (`MAX_USBCTRL_VENDORREQ_TIMES` is 1 without `CONFIG_VENDOR_REQ_RETRY`).
  Counterparts: zero failures in 45 s with the injector off (ambient, busy
  ~2%); one in 60 s at MCS5/40 (busy ~68%); zero in 60 s each at MCS1/20
  and 6M/20 - but the 40 MHz witness's CLM read those at only 6% / 29% busy,
  so 20 vs 40 MHz and airtime are not separated. The vendor's 0x4E0 write
  after an always-on-section access (`usbctrl_vendorreq`, rtw88
  `rtw_usb_reg_sec`) is not ported and was not tested as a cause.
- **BE retries back off; MGMT's do not.** Power-on REG_EDCA_BE_PARAM reads
  `0x0000a42b`: TXOP limit already 0 (the backend never writes BE), CW
  15..1023. With the peer not ACKing (RTL8812BU, MCS4, retry 16) a BE
  frame's 17 airings took 63.8 ms against 8.4 ms on MGMT, all from the
  window doubling; `be_fast_retry` brought it to 9.2 ms. The knob semantics
  live in `DeviceConfig::Tx` (`data_on_be`, `be_fast_retry`,
  `ac_lifetime_us`). Here: applied on the 8822B with three bulk-OUT
  endpoints only (`ac_queue_ok`, `AdapterCaps::tx_ac_lifetime_ok`), from
  both `Init` and `InitWrite`; the 8821C logs that it is not applied.
  Measured on one 8812BU sending to an MT7612U, ch 100, near field, against
  stock master: a peer that never ACKs, delivered age max 1.18 s stock and
  with the knobs off, 68.8 ms at `ac_lifetime_us=68000`, 20.8 ms at 20000
  (all three knobs on). Saturated MCS2 steady state 14.1-14.2 Mbit/s stock
  and knobs off, 13.0 with the knobs on: the price of the bound.

## TX power

Per-rate indices are computed in software and written 4 rates per dword into
`0x1d00` (path A) / `0x1d80` (path B). Two shapes feed that block: the 8821C's
programmed-efuse vendor formula (`base + (min(by_rate, lmt) - rs)`) and the
shared efuse walk both variants use otherwise.

A caller table (`SetTxPowerRateDiffs`) replaces either shape via
`write_txagc_diffs`, anchored on the HT 1SS section index taken **pre-offset
and pre-rail** — clamping the anchor first would rebuild the shape off a
saturated base. Resolution is the family's 0.5 dB step. Rows the table does not
describe (MCS8-15, VHT) are written explicitly AT the anchor rather than left
alone, because the previous apply left per-section-distinct values there. On an
unprogrammed EFUSE there is no baseline to anchor on: that path warns loudly
and leaves TXAGC at the BB-table default rather than silently flattening.

`SetMonitorChannel` and a cross-band `FastRetune` re-apply only when a knob is
active — the table counts as one, or a channel change would silently revert to
the calibrated shape.

## Per-packet TX power

The 8822B/8821C descriptor `TXPWR_OFSET` is a hardware LUT
(0/-3/-7/-11/+3/+6 dB); session default via `SetTxPacketPowerStep`.

## CCX energy sensing (`clm` / `nhm_env`)

**`Stop()` forgets any armed busy window** — the rule, and the residual it
does not close, are at `IRadio::ArmChannelBusy`, the one declaration site
where they can be kept true. What is specific to this die:

Measured on an RTL8822BU with the reset removed: arm, `Stop()`, retune, read
reports `spoil=retuned`; with it, `spoil=none`. Note this `Stop()` does NOT
tear the chip down — it only joins `stop_pwrtrack()`/`stop_dig()` — so after
the reset the sampled path still answers, with a live 2 ms window. That is
why the on-air `revive` arm asserts the spoil REASON rather than the reading's
validity: asserting "invalid" would encode another family's teardown depth as
a contract and fail this one. Neither joined thread takes the CCX lock.

`GetRxEnergy(with_nhm=true)` runs the shared CCX window (`src/NhmReader.h`) on
the 11AC register map; on-air validated on an RTL8822BU.

**`nhm_env` is blind to a steady interferer here, and `dig_step()` is why.** The
NHM thresholds are referenced to the live IGI, and this generation's DIG window
spans `0x1c`–`0x3e` — 34 steps — and runs unconditionally. Under a 5 MHz
non-802.11 carrier it walked IGI 28 → 40, taking the thresholds with it: the
histogram stayed parked at bucket 2 and `nhm_env` separated by **0** across
repetitions ("within noise") against an interferer that moved `fa_ofdm` 0 → 318.
`clm` still separated, but only 0 → 4. Narrowing this window, or pinning IGI
across the NHM window, is the fix — both are constants in our own code.

The quiet-channel half does work: `[0,0,255,0,…]` reduces to `busy` 100 /
`ratio` 100 / **`env` 0**, which is the defect `ChannelScore.cpp` cites (by
name, on this chip) as its reason for excluding NHM from scoring.

In a **TX session** every counter including `clm` pins at zero with a carrier
present that the same adapter measures fine in RX — so CLM does not unblock
TX-side sensing here, and dying alongside FA/CCA points at a shared counter/CCX
enable the TX bring-up never sets rather than at the DIG loop.
