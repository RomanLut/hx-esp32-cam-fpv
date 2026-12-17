#ifndef DEVOURER_MEDIATEK_PROBE_H
#define DEVOURER_MEDIATEK_PROBE_H

/* Chip-family routing for MediaTek USB ids that more than one backend lists.
 *
 * mt76 keeps one USB id table per family and lets probe() decide: an id in two
 * tables binds whichever driver's probe accepts MT_ASIC_VERSION. devourer
 * dispatches before any backend exists, so for those ids it reads the same
 * register itself, here, and routes on the answer. Today that is one id,
 * 7392:b711, listed by both mt76x0/usb.c and mt76x2/usb.c
 * (mt76x0u/Mt76x0uUsbIds.h).
 *
 * The family sets are mt76x02.h's is_mt76x0() and is_mt76x2() verbatim
 * (reference/mt76 @ be5ce79). The read is the transfer both MediaTek
 * backends use for every register (mt76's __mt76u_rr): vendor request
 * MULTI_READ (0x07), wValue = address bits 31:16, wIndex = bits 15:0, four
 * bytes little-endian. MT_ASIC_VERSION is offset 0 in the always-on CSR
 * block, so it answers before power-on and before firmware, which is when
 * mt76x2u_probe() and mt76x0u_probe() read it too.
 *
 * The read does NOT use libusb_control_transfer. libusb's synchronous wrapper
 * reads the transfer's completion flag with no synchronisation against the
 * thread that set it, so it races any event thread already pumping the same
 * context - and in a process with a second radio running, one is (see the
 * sync-transfer note in src/mt76usb/usb.cpp). It is submitted through the async
 * API and waited on with an acquire/release flag instead, pumping the
 * context's events itself or waiting as an event waiter, as the backends do.
 * A transfer that does not come back even after a cancel is abandoned to its
 * callback, which frees it, and the read is not retried: a chip that ignores
 * EP0 would only cost another ~4 s and leave another transfer behind. */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <new>
#include <optional>
#include <thread>

#include <libusb.h>

namespace devourer {
namespace mediatek {

enum class Family { Unknown, Mt76x0, Mt76x2 };

/* mt76_chip(): the upper half of MT_ASIC_VERSION. */
constexpr uint16_t chip_of(uint32_t asic_version) {
  return static_cast<uint16_t>(asic_version >> 16);
}

constexpr Family family_of(uint32_t asic_version) {
  const uint16_t c = chip_of(asic_version);
  if (c == 0x7610 || c == 0x7630 || c == 0x7650)
    return Family::Mt76x0;
  if (c == 0x7612 || c == 0x7632 || c == 0x7662 || c == 0x7602)
    return Family::Mt76x2;
  return Family::Unknown;
}

constexpr const char *family_name(Family f) {
  return f == Family::Mt76x0   ? "mt76x0"
         : f == Family::Mt76x2 ? "mt76x2"
                               : "unknown";
}

constexpr uint8_t kVendMultiRead = 0x07;
constexpr uint32_t kRegAsicVersion = 0x0000;

namespace detail {

enum : int { kPending = 0, kDone = 1, kAbandoned = 2 };

struct CtrlRead {
  std::atomic<int> state{kPending};
  libusb_transfer *t = nullptr;
  unsigned char buf[LIBUSB_CONTROL_SETUP_SIZE + 4] = {};
};

inline void free_ctrl_read(CtrlRead *x) {
  libusb_free_transfer(x->t);
  delete x;
}

inline void LIBUSB_CALL ctrl_read_done(libusb_transfer *t) {
  auto *x = static_cast<CtrlRead *>(t->user_data);
  /* Release: the waiter's acquire orders its read of the buffer after
   * everything libusb did here. Last party to arrive frees. */
  if (x->state.exchange(kDone, std::memory_order_acq_rel) == kAbandoned)
    free_ctrl_read(x);
}

/* One MULTI_READ of four bytes at `addr`. LIBUSB_ERROR_* or the byte count.
 * When the transfer never came back, even after a cancel, it is left to its
 * callback to free, *abandoned is set and LIBUSB_ERROR_TIMEOUT returned: only
 * that path sets the flag, so a submit error (which may also be
 * LIBUSB_ERROR_OTHER) is never mistaken for it. */
inline int ctrl_read32(libusb_context *ctx, libusb_device_handle *h,
                       uint32_t addr, unsigned timeout_ms, uint32_t *out,
                       bool *abandoned) {
  *abandoned = false;
  auto *x = new (std::nothrow) CtrlRead;
  if (!x)
    return LIBUSB_ERROR_NO_MEM;
  x->t = libusb_alloc_transfer(0);
  if (!x->t) {
    delete x;
    return LIBUSB_ERROR_NO_MEM;
  }
  const uint8_t type = static_cast<uint8_t>(LIBUSB_ENDPOINT_IN) |
                       static_cast<uint8_t>(LIBUSB_REQUEST_TYPE_VENDOR) |
                       static_cast<uint8_t>(LIBUSB_RECIPIENT_DEVICE);
  libusb_fill_control_setup(x->buf, type, kVendMultiRead,
                            static_cast<uint16_t>(addr >> 16),
                            static_cast<uint16_t>(addr & 0xffff), 4);
  libusb_fill_control_transfer(x->t, h, x->buf, ctrl_read_done, x, timeout_ms);
  int rc = libusb_submit_transfer(x->t);
  if (rc) {
    free_ctrl_read(x);
    return rc;
  }
  const auto cancel_at = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(timeout_ms) +
                         std::chrono::seconds(2);
  const auto give_up_at = cancel_at + std::chrono::seconds(2);
  bool cancelled = false;
  while (x->state.load(std::memory_order_acquire) != kDone) {
    struct timeval tv = {0, 20000};
    const int r = libusb_handle_events_timeout_completed(ctx, &tv, nullptr);
    if (r < 0 && r != LIBUSB_ERROR_INTERRUPTED) /* a dead context: don't spin */
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto now = std::chrono::steady_clock::now();
    if (!cancelled && now > cancel_at) {
      libusb_cancel_transfer(x->t);
      cancelled = true;
    } else if (cancelled && now > give_up_at) {
      int expect = kPending;
      if (x->state.compare_exchange_strong(expect, kAbandoned,
                                           std::memory_order_acq_rel)) {
        *abandoned = true; /* the callback frees it */
        return LIBUSB_ERROR_TIMEOUT;
      }
      break; /* completed after the check above: read it as usual */
    }
  }
  switch (x->t->status) {
  case LIBUSB_TRANSFER_COMPLETED:
    rc = x->t->actual_length;
    break;
  case LIBUSB_TRANSFER_NO_DEVICE:
    rc = LIBUSB_ERROR_NO_DEVICE;
    break;
  case LIBUSB_TRANSFER_TIMED_OUT:
    rc = LIBUSB_ERROR_TIMEOUT;
    break;
  default:
    rc = LIBUSB_ERROR_IO;
    break;
  }
  if (rc == 4) {
    const unsigned char *b = libusb_control_transfer_get_data(x->t);
    *out = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
           (static_cast<uint32_t>(b[2]) << 16) |
           (static_cast<uint32_t>(b[3]) << 24);
  }
  free_ctrl_read(x);
  return rc;
}

} // namespace detail

/* Outcome of one probe attempt, as read_asic_version's retry policy sees it. */
struct ProbeAttempt {
  int rc;         /* byte count or LIBUSB_ERROR_* */
  bool abandoned; /* the transfer is still with libusb */
};

/* The retry policy, separate from the transfer so it can be tested:
 * `attempt(&v)` makes one read. nullopt when every attempt fails, or at once
 * when the device is gone or a transfer had to be abandoned (one abandoned
 * control transfer on EP0 is enough: the caller falls through to a backend
 * that identifies the chip itself). Other errors, a failed submission
 * included, are retried. `*abandoned`, if given, says whether the last attempt
 * left a transfer with libusb. */
template <typename Attempt>
std::optional<uint32_t> read_asic_version_with(Attempt &&attempt, int attempts,
                                               bool *abandoned = nullptr) {
  if (abandoned)
    *abandoned = false;
  for (int i = 0; i < attempts; ++i) {
    uint32_t v = 0;
    const ProbeAttempt r = attempt(&v);
    if (r.rc == 4)
      return v;
    if (r.abandoned) {
      if (abandoned)
        *abandoned = true;
      break;
    }
    if (r.rc == LIBUSB_ERROR_NO_DEVICE)
      break;
  }
  return std::nullopt;
}

/* MT_ASIC_VERSION, by read_asic_version_with's policy. `ctx` is the context
 * `h` was opened on: its events are pumped for the transfer. */
inline std::optional<uint32_t>
read_asic_version(libusb_context *ctx, libusb_device_handle *h,
                  int attempts = 3, unsigned timeout_ms = 300,
                  bool *abandoned = nullptr) {
  if (abandoned)
    *abandoned = false;
  if (!h)
    return std::nullopt;
  return read_asic_version_with(
      [&](uint32_t *v) {
        ProbeAttempt r{};
        r.rc = detail::ctrl_read32(ctx, h, kRegAsicVersion, timeout_ms, v,
                                   &r.abandoned);
        return r;
      },
      attempts, abandoned);
}

} // namespace mediatek
} // namespace devourer

#endif /* DEVOURER_MEDIATEK_PROBE_H */
