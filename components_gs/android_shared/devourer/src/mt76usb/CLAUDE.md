# src/mt76usb/ — the MediaTek USB transport

What `mt76/usb.c` is to the kernel's mt76x2u and mt76x0u: the chip-independent
half of both MediaTek backends. `src/mt7612u/` and `src/mt76x0u/` derive their
device from `mt76usb_dev` and call this through their own `mt_` / `mt0_`
inline wrappers (`internal.h` of each), so a fix here lands in both. Compiled
once when either backend option is on.

- `usb.cpp`: synchronous control and bulk transfers built on libusb's **async**
  API with an acquire/release completion flag — never `libusb_control_transfer`
  or `libusb_bulk_transfer`, whose completion check races the ring's event
  thread (ThreadSanitizer on hardware). The vendor-request register accessors
  (`rr_chk`/`rr`/`wr`/`rmw`), the per-device `io_err` accumulator (writes are
  best-effort; a sequence brackets itself with `io_clear` / `io_errors`), the EP 4
  drain, and `mt76usb_rx_entry_len` (the kernel's `mt76u_get_rx_entry_len`).
- `ring.cpp`: the RX ring on EP 0x84 (a backend plugs its parser in through
  `mt76usb_rx_ops`), the optional TX ring on EP 0x04 (MT7612U), the event
  thread.

Rules that hold for every caller:

- **Nothing libusb owns is ever freed.** A sync transfer that does not come
  back after a cancel is abandoned to its callback, which frees it without
  touching the device; a ring that does not drain is leaked with its slots
  detached. Either sets `transfers_stranded`, after which the owner must not
  close the handle or context and no new ring may start.
- **Never stop the ring from its own callback.** `mt76usb_ring_stop` refuses on
  the event thread (`MT76USB_RING_STOP_REFUSED`); both backends' close paths
  refuse with it.
- **EP 4 has one reader** (`ep4_owner`: NONE / RING / SYNC, compare-exchange
  transitions, RING claimed under `io_lock`). An MCU reply wait drains EP 4
  only when nobody owns it — data parked there holds back MCU replies on EP 5
  (`src/mt7612u/CLAUDE.md`, "MCU replies and EP 4").
- **Polls:** `mt76usb_poll` / `mt76usb_poll_msec` are the kernel's read budgets
  (`timeout/10 + 1` reads), not deadlines — port a kernel call site with its
  kernel arguments. `mt76usb_poll_deadline` is the wall-clock form the MT7612U's
  call sites were measured with; do not use it for new ports.
