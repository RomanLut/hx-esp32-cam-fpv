# src/mt76x0u/ — MT76x0U (MT7610U / MT7630U / MT7650U) working context

A receive-only monitor backend, ported from the kernel's `mt76x0u`
(`reference/mt76` @ `be5ce79`). Code map and every deliberate departure from
the kernel: `README.md` here. Measurements (two MT7610U units, native and over
WSL2 + usbipd): `docs/mt76x0u.md`. The USB transport is `src/mt76usb/`.

## Layers

- C library (`include/mt76x0u/mt76x0u.h`, C ABI, `mt0_` internals): open by
  adopting the caller's handle, bring-up, channel set, calibration tick, RX
  ring, MAC start/stop.
- `Mt76x0uRadio` (`IRadio`): locking rules are in `Mt76x0uRadio.h` — ring
  before receiver, filter after the MAC start, frames cross to the
  `StartRxLoop` thread through a queue, ring teardown and close never under
  `_mu`. `send_packet` is refused; `SetCcaMode` warns and does nothing.

## Facts that are easy to break

- **Receive path ordering**: the ring drains EP 0x84 before MAC RX is enabled,
  and MAC RX goes off before the ring is cancelled (`mt76x0u_rx_quiesce`). The
  MT7612U wedges below USB without it; this family shares the DMA design.
- **No USB reset at open** for this family (`src/UsbOpen.cpp`): the reset
  rewinds the in-band command ring while the running firmware's index stays
  put, and warm bring-ups then alternate fail/ok. The shared id `7392:b711`
  decides by reading the chip.
- **Warm start keeps the firmware** and needs no firmware file; there is no
  forced re-upload (it jams the RX DMA). Every warm start drains EP 0x84 if
  RX_BUSY and pulses the PBF DMA|PBF reset (`init.cpp` `warm_dma_reset`).
  Clearing `MT_MCU_COM_REG0` by hand and bringing up again is that forced
  re-upload — it reproduces the jam, it is not a cold start.
- **`Stop()` leaves the chip powered** with its firmware running (the kernel
  powers off), so the next start is warm.
- **Cold start over USB/IP**: the chip drops the first EP0 read after the
  firmware start command; `mt0_fw_wait_running` reads once per attempt and
  writes `MT_FCE_PSE_CTRL` after a read with no answer.
- **Channel set runs once** by default, as `mt76x0_set_channel`;
  `mt76x0u_set_tune_twice` / `tune_twice` runs two passes (wifit3's advice,
  not reproduced as needed).
- **RX**: one transfer is one frame (RX bulk aggregation off). The parser
  drops what the kernel drops (DMA length word, MPDU_LEN past it) — there is
  no FCS to catch a bad completion later. RSSI correction reads the packed
  `rx_corr` word once per frame.
- **Polls use kernel arguments** (`mt0_poll` = `mt76_poll`, `mt0_poll_msec` =
  `mt76_poll_msec`): read budgets, not deadlines.

## Tests

`ctest` with `DEVOURER_MT76X0U=ON`: id table vs the kernel, generated tables
(`tools/extract_mt76x0u_tables.py --check`), EEPROM decode, channel math,
firmware framing and the start wait, MCU late-reply handling, the RX parser
and ring, and `mt76x0u_wire` (the library against `tests/mt76x0u_wire_model.py`).
`tools/mt76x0u_recover.cpp` (target `mt76x0u_recover`) is the step-by-step
bench probe; `rx CH SECS` prints delivered / dropped frames against the MAC's
own counters.
