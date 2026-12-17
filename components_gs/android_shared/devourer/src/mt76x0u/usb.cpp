/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Open, identify and close for the MT76x0U. The transport underneath - the
 * vendor-request register I/O, the synchronous transfers and the RX ring - is
 * src/mt76usb, shared with the MT7612U (mt76/usb.c serves both in the
 * kernel); this file is what differs per chip, plus the subtree's log sink.
 */
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#include "internal.h"

/* See the LOG/WARN/ERR contract in internal.h. The whole line is formatted
 * first and emitted with one fwrite + fflush: two stdio calls could interleave
 * with a line from the libusb event thread, and an unflushed stderr can stall
 * a piped consumer mid-bring-up. Truncation is silent and deliberate - a
 * diagnostic is not worth a heap allocation on a path that may already be
 * failing. */
/* Set before threads start, read from the RX event thread; see the contract on
 * mt76x0u_set_log_sink() in the public header. */
static mt76x0u_log_sink g_log_sink;
static void            *g_log_user;

void mt76x0u_set_log_sink(mt76x0u_log_sink sink, void *user)
{
	g_log_sink = sink;
	g_log_user = user;
}

/* The built-in sink, and the only place this library names stderr or devourer's
 * line format. A host that installs its own sink gets the bare message and
 * applies its own prefix, so nothing double-prefixes. */
static void default_sink(void *user, char level, const char *line)
{
	char out[544];
	int n;

	(void)user;
	n = snprintf(out, sizeof out, "devourer [%c] mt76x0u: %s\n", level, line);
	if (n < 0)
		return;
	if ((size_t)n > sizeof out - 1)
		n = (int)(sizeof out - 1);
	/* One line, one fwrite + fflush: per-line atomicity against the event
	 * thread, and no pipe-buffering stall for a subprocess supervisor. Same
	 * reasoning as devourer's Logger::emit and src/Event.h. */
	fwrite(out, 1, (size_t)n, stderr);
	fflush(stderr);
}

void mt0_diag(char level, const char *fmt, ...)
{
	char msg[512];
	int n;
	va_list ap;

	va_start(ap, fmt);
	n = vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	/* vsnprintf returns what it WOULD have written; the buffer is already
	 * NUL-terminated at the truncation point, so nothing more is needed. */

	if (g_log_sink)
		g_log_sink(g_log_user, level, msg);
	else
		default_sink(NULL, level, msg);
}

/* --- MT76x0U-specific: identify, adopt, close ----------------------------- */

/*
 * mt76x02.h is_mt76x0(): mt76_chip() (MT_ASIC_VERSION >> 16) is 0x7610, 0x7630
 * or 0x7650. Checked read: 0xffffffff is a legitimate register value on this
 * family (MT_MAC_CSR0 reads it while the core comes up), so a failed transfer
 * must not be mistaken for a chip id.
 */
static int mt0_identify(struct mt76x0u_dev *d, const char **err)
{
	uint32_t rev;

	if (mt0_rr_chk(d, MT_ASIC_VERSION, &rev)) {
		if (err) *err = "MT_ASIC_VERSION read failed";
		return -1;
	}
	d->rev = rev;
	const uint16_t chip = (uint16_t)(rev >> 16);
	if (chip != 0x7610 && chip != 0x7630 && chip != 0x7650) {
		if (err) *err = "not an mt76x0 (unexpected MT_ASIC_VERSION)";
		return -1;
	}
	d->is_mt7630 = chip == 0x7630;
	/* Informational: the kernel prints it beside ASIC_VERSION. It may read
	 * 0 or ~0 until the MAC is up, which mt0_bring_up() waits for. */
	if (mt0_rr_chk(d, MT_MAC_CSR0, &d->mac_rev))
		d->mac_rev = 0;
	LOG("ASIC revision %08x, MAC revision %08x%s", d->rev, d->mac_rev,
	    d->is_mt7630 ? " (MT7630 combo strap)" : "");
	return 0;
}

/*
 * Adopt a handle the caller opened, reset and claimed interface 0 on. No reset
 * here (it would invalidate the caller's handle) and no kernel-driver detach
 * (the caller dealt with it). The kernel's probe-time power sequence and the
 * warm-start check are mt0_bring_up()'s (init.cpp), which owns
 * MT_WLAN_FUN_CTRL.
 */
int mt0_adopt(struct mt76x0u_dev *d, libusb_device_handle *h,
              libusb_context *ctx, const char **err)
{
	if (!h) { if (err) *err = "no USB handle"; return -1; }
	d->diag = mt0_diag;
	/* Before mt0_identify(): the sync transfers draw on the pool. */
	mt76usb_state_init(d);
	d->h = h;
	d->ctx = ctx;
	return mt0_identify(d, err);
}

/* The caller owns the handle and the context (the adopt path is the only one),
 * so this releases neither. */
void mt0_close(struct mt76x0u_dev *d)
{
	mt76usb_state_destroy(d);
	if (d->wrlog) { fclose(d->wrlog); d->wrlog = NULL; }
	if (d->mculog) { fclose(d->mculog); d->mculog = NULL; }
	if (d->transfers_stranded)
		ERR("close: transfers still owned by libusb - the caller must not "
		    "release the interface or close the handle under them");
	d->h = NULL;
	d->ctx = NULL;
}

/* --- public lifecycle --------------------------------------------------- */

struct mt76x0u_dev *mt0_open_hooked(const mt0_io_hook *hook, int no_2ghz,
                                    const char **err)
{
	struct mt76x0u_dev *d = NULL;

	try {
		d = new mt76x0u_dev{};
	} catch (...) {
		d = NULL;
	}
	if (!d) {
		if (err) *err = "out of memory";
		return NULL;
	}
	d->io_hook = hook;
	d->no_2ghz = no_2ghz ? 1 : 0;
	/* Any non-NULL handle: with the hook set, nothing dereferences it. */
	if (mt0_adopt(d, (libusb_device_handle *)hook, NULL, err)) {
		mt0_close(d);
		delete d;
		return NULL;
	}
	return d;
}

struct mt76x0u_dev *mt76x0u_open_handle(void *h, void *ctx, int no_2ghz,
                                        const char **err)
{
	struct mt76x0u_dev *d = NULL;

	/* nothrow does not cover a member constructor that allocates, and
	 * nothing may throw across the extern "C" boundary. */
	try {
		d = new mt76x0u_dev{};
	} catch (...) {
		d = NULL;
	}
	if (!d) {
		if (err) *err = "out of memory";
		return NULL;
	}
	d->no_2ghz = no_2ghz ? 1 : 0;
	if (mt0_adopt(d, (libusb_device_handle *)h, (libusb_context *)ctx, err)) {
		mt0_close(d);
		delete d;
		return NULL;
	}
	return d;
}

void mt76x0u_close(struct mt76x0u_dev *d)
{
	if (!d) return;
	/* From the RX callback the ring cannot be stopped (mt0_async_stop
	 * refuses), so neither can the device it delivers from be freed. */
	if (mt0_async_stop(d) == MT76USB_RING_STOP_REFUSED) {
		ERR("close refused: called from the RX callback");
		return;
	}
	mt0_close(d);
	/* Safe even when stranded: a leaked ring's slots are detached from `d`,
	 * and an abandoned sync transfer's callback frees itself without the
	 * device (src/mt76usb/usb.cpp). The handle and context are the
	 * caller's, and must outlive those transfers. */
	delete d;
}

uint32_t mt76x0u_asic_version(const struct mt76x0u_dev *d) { return d ? d->rev : 0; }
uint32_t mt76x0u_mac_version(const struct mt76x0u_dev *d) { return d ? d->mac_rev : 0; }
int mt76x0u_is_mt7630(const struct mt76x0u_dev *d) { return d ? d->is_mt7630 : 0; }
int mt76x0u_no_2ghz(const struct mt76x0u_dev *d) { return d ? d->no_2ghz : 0; }
