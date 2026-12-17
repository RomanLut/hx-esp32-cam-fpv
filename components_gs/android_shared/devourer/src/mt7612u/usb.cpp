/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Open, identify, recover and close for the MT7612U, plus the subtree's log
 * sink. The transport underneath - vendor-request register I/O, synchronous
 * transfers, the async rings - is src/mt76usb, shared with the MT76x0U; its
 * wire encoding is mt76/usb.c's (verified against usbmon, see
 * ../../INVESTIGATION.md §11).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
/* The adapter lock below is POSIX file locking. MSVC has none of these headers;
 * see lock_adapter() for what Windows does instead. */
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "internal.h"

/* See the LOG/WARN/ERR contract in internal.h. The whole line is formatted
 * first and emitted with one fwrite + fflush: two stdio calls could interleave
 * with a line from the libusb event thread, and an unflushed stderr can stall
 * a piped consumer mid-bring-up. Truncation is silent and deliberate - a
 * diagnostic is not worth a heap allocation on a path that may already be
 * failing. */
/* Set before threads start, read from the RX event thread; see the contract on
 * mt7612u_set_log_sink() in the public header. */
static mt7612u_log_sink g_log_sink;
static void            *g_log_user;

void mt7612u_set_log_sink(mt7612u_log_sink sink, void *user)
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
	n = snprintf(out, sizeof out, "devourer [%c] mt7612u: %s\n", level, line);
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

void mt_diag(char level, const char *fmt, ...)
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

/* Seed the TX power and confirm this really is an MT7612 before anything
 * writes to it. Shared by both open paths. */
static int mt_identify(struct mt7612u_dev *d, const char **err)
{
	/* 0.5 dB units, as mt76's txpower_conf = power_level * 2. 20 dBm is a
	 * conservative seed; mt7612u_set_txpower() overrides it. */
	if (!d->txpower_conf)
		d->txpower_conf = 40;

	d->rev = mt_rr(d, MT_ASIC_VERSION);
	if ((d->rev >> 16) != 0x7612) {
		if (err) *err = "not an MT7612 (unexpected MT_ASIC_VERSION)";
		return -1;
	}
	return 0;
}

/*
 * Recover from a previous run that died mid transfer.  A USB port reset does
 * not reach any of this: afterwards register reads and writes still round-trip
 * and the MAC and RF are fine, but every bulk OUT NAKs and the next firmware
 * upload times out at its first chunk - the kernel mt76x2u driver cannot bind
 * such a device either.  Two tiers, told apart by MT_USB_U3DMA_CFG:
 *
 *   0x00c00020, TX_BUSY clear: isolated one step at a time - clear_halt on all
 *   four endpoints, MAC + USB DMA stop, WLAN_EN/WLAN_CLK_EN down and the PBF
 *   block reset each left it wedged; pulsing TX_CLR alone clears it (3/3).
 *   mt76 declares TX_CLR and writes it nowhere.
 *
 *   0x80c00020, TX_BUSY stuck: the pulse loop below has NOT been seen to clear
 *   it, nor has anything else tried so far; the vendor-derived UDMA/IFDMA reset
 *   sequence in docs/mt7612u-usb-wedge.md (bringup swreset) is the untested
 *   candidate.  The WARN is the honest verdict.
 *
 * The receive direction gets its own clean-up: mt_rx_flush() runs from
 * mt_mac_stop(), which a killed process never reaches.  Silence the receiver
 * BEFORE draining or it refills as fast as it is read.
 *
 * This runs on BOTH open paths.  It lived in mt_open() alone, which left the
 * consumer this subtree exists for - a libusb-owning caller arriving through
 * mt7612u_open_handle() / mt_adopt() - paying both mt_fw_init() attempts and
 * failing with the exact error the recovery removes.
 */
void mt_recover_usb(struct mt7612u_dev *d)
{
	uint32_t cfg;

	/* A wedge experiment must not have its recovery hidden inside open().
	 * With this set, open() observes and reports but repairs nothing.  It is
	 * a field rather than a getenv(): the tool that wants the behaviour sets
	 * it (bringup does, from MT7612U_NO_AUTORECOVER).
	 *
	 * The same is now true of adapter selection: d->dev_selector replaced the
	 * getenv("MT7612U_DEV") that open_selected() used to read, and
	 * mt7612u_open_selected() is the public way to pass it. This library reads
	 * no environment at all. */
	if (d->no_autorecover) {
		if (mt_rr_chk(d, CFG_ADDR(MT_USB_U3DMA_CFG), &cfg))
			LOG("auto-recovery disabled: U3DMA_CFG unreadable");
		else
			LOG("auto-recovery disabled: U3DMA_CFG=0x%08x", cfg);
		return;
	}

	mt_wr(d, MT_MAC_SYS_CTRL, 0);
	mt_rx_flush(d);

	/* Checked read: mt_rr() reports a failed control transfer as ~0u, which
	 * has TX_BUSY set.  One EP0 hiccup would otherwise send a healthy adapter
	 * through TX_BULK_EN off, twenty TX_CLR pulses (400 ms) and a false "still
	 * busy" verdict.  A read we cannot trust is not evidence of a wedge. */
	if (mt_rr_chk(d, CFG_ADDR(MT_USB_U3DMA_CFG), &cfg)) {
		WARN("U3DMA_CFG unreadable on open - skipping wedge recovery");
		return;
	}

	if (cfg & MT_USB_DMA_CFG_TX_BUSY) {
		WARN("USB TX DMA busy on open - a previous run died mid transfer");
		mt_clear(d, CFG_ADDR(MT_USB_U3DMA_CFG), MT_USB_DMA_CFG_TX_BULK_EN);
		for (int i = 0; i < 20; i++) {
			mt_set(d, CFG_ADDR(MT_USB_U3DMA_CFG), MT_USB_DMA_CFG_TX_CLR);
			mt_usleep(20000);
			mt_clear(d, CFG_ADDR(MT_USB_U3DMA_CFG), MT_USB_DMA_CFG_TX_CLR);
			if (!mt_rr_chk(d, CFG_ADDR(MT_USB_U3DMA_CFG), &cfg) &&
			    !(cfg & MT_USB_DMA_CFG_TX_BUSY))
				break;
		}
		mt_set(d, CFG_ADDR(MT_USB_U3DMA_CFG), MT_USB_DMA_CFG_TX_BULK_EN);
		if (mt_rr_chk(d, CFG_ADDR(MT_USB_U3DMA_CFG), &cfg))
			WARN("USB TX DMA state unreadable after recovery");
		else if (cfg & MT_USB_DMA_CFG_TX_BUSY)
			WARN("USB TX DMA still busy - this open will likely fail; "
			     "see docs/mt7612u-usb-wedge.md");
		else
			LOG("USB TX DMA recovered");
	} else {
		mt_set(d, CFG_ADDR(MT_USB_U3DMA_CFG), MT_USB_DMA_CFG_TX_CLR);
		mt_usleep(20000);
		mt_clear(d, CFG_ADDR(MT_USB_U3DMA_CFG), MT_USB_DMA_CFG_TX_CLR);
	}
}

int mt_adopt(struct mt7612u_dev *d, libusb_device_handle *h,
             libusb_context *ctx, const char **err)
{
	if (!h) { if (err) *err = "no USB handle"; return -1; }
	d->diag = mt_diag;
	/* Before mt_identify(): the sync transfers draw on the pool. */
	mt76usb_state_init(d);
	d->h = h;
	d->ctx = ctx;
	d->owns_handle = 0;
	d->kernel_was_attached = 0;
	if (mt_identify(d, err))
		return -1;
	/* Same recovery mt_open() gets: this is the path the IRadio backend
	 * takes, and a killed previous run wedges the device for it identically. */
	mt_recover_usb(d);
	return 0;
}

/*
 * Open one MT7612U, honouring the caller's selector when more than one is
 * attached.
 *
 * libusb_open_device_with_vid_pid() returns whichever matching device
 * enumerates first, which is fine with one adapter and silently ambiguous
 * with two - a measurement then attributes itself to whichever unit the bus
 * happened to hand over. The selector takes a "bus-port" as lsusb and sysfs
 * spell it ("2-1"), or a bare index into the matches in enumeration order.
 * It is passed in, never read from the environment: bringup fills it from
 * MT7612U_DEV, and a library consumer passes whatever its own config says.
 * Messages below therefore name "the selector", not that variable - a caller
 * that is not bringup would be told to set something it does not use.
 *
 * mt7612u_open_selected() is the public way to pass it; mt7612u_open() is
 * that with NULL. Nothing in this library reads the environment.
 */
/*
 * Exclusive per-adapter lock - the same lock devourer's own UsbDeviceLock
 * takes, deliberately byte-identical in key and path so the two contend.
 *
 * Two consumers on one MT7612U is not a race that resolves badly, it is the
 * one failure neither driver recovers from: the loser blocks inside a USB
 * ioctl in uninterruptible sleep, where SIGKILL does not reach it.
 * src/UsbDeviceLock.h describes the same symptom in the same words, which is
 * why this mirrors it rather than inventing a second scheme.
 *
 * That mirroring is the whole point. A lock file of our own would make
 * `bringup` and `rxdemo` invisible to each other and reproduce the wedge
 * across the two tools, which is exactly the case this is meant to stop:
 *   key   bus + USB port path, e.g. "3-1.4", with UsbDeviceLock's
 *         "-a<address>" fallback when the backend reports no port path
 *   path  "/tmp" + "/devourer-usb-" + key + ".lock"  (UsbDeviceLock's default)
 *   flags O_CREAT|O_RDWR|O_NOFOLLOW, 0666, then flock(LOCK_EX|LOCK_NB)
 *
 * Fail-open vs fail-closed follows UsbDeviceLock too: genuine contention
 * refuses, while an infrastructure failure (read-only tmpdir) warns and
 * proceeds, so a quirky environment never bricks an otherwise-working open.
 *
 * flock is released by the kernel on process death however it arrives, so
 * there are no stale locks to clean up - which matters precisely because
 * these processes sometimes die badly.
 */
static void adapter_key(libusb_device *dev, char *out, size_t n)
{
	uint8_t ports[8];
	int np = libusb_get_port_numbers(dev, ports, sizeof ports);
	int off = snprintf(out, n, "%u", libusb_get_bus_number(dev));

	if (np <= 0) {
		snprintf(out + off, n - (size_t)off, "-a%u",
		         libusb_get_device_address(dev));
		return;
	}
	for (int i = 0; i < np && off > 0 && (size_t)off < n; i++)
		off += snprintf(out + off, n - (size_t)off, "%s%u",
		                i ? "." : "-", ports[i]);
}

/* Drop this device's adapter lock, if it is holding one. */
static void unlock_adapter(struct mt7612u_dev *d)
{
#if !defined(_WIN32)
	if (d && d->lock_fd >= 0) { close(d->lock_fd); d->lock_fd = -1; }
#else
	(void)d;
#endif
}

/* Returns a held fd, -1 to proceed unlocked (infrastructure failure), or
 * -2 when another process holds the adapter and the caller must refuse. */
#if defined(_WIN32)
static int lock_adapter(libusb_device *dev, const char **err)
{
	/* Not ported. The Linux interlock above works by contending for the SAME
	 * lock file UsbDeviceLock uses; on Windows UsbDeviceLock is a named mutex
	 * instead (UsbDeviceLock.cpp), so a file lock here would exclude nobody
	 * and mirroring the mutex would be a second copy of a mechanism the
	 * devourer path already owns. Exclusivity on Windows therefore comes from
	 * UsbDeviceLock, which WiFiDriver takes before it ever reaches this
	 * library. What is genuinely unprotected is a direct mt7612u_open() with
	 * no devourer around it - the bench tool's case, and the bench is Linux.
	 * Proceed unlocked rather than refuse: fail-open is what the POSIX path
	 * does for an infrastructure failure too. */
	(void)dev; (void)err;
	return -1;
}
#else
static int lock_adapter(libusb_device *dev, const char **err)
{
	/* "/tmp" literally, and deliberately NOT getenv("TMPDIR"): the whole
	 * point of this lock is to contend with the C++ UsbDeviceLock, and that
	 * one takes its directory from DeviceConfig usb.lock_dir defaulting to
	 * "/tmp" (UsbDeviceLock.cpp:101) without ever consulting the
	 * environment. Reading TMPDIR here would put the two on different files
	 * whenever it is set, and the exclusion would lapse silently - which
	 * costs exactly what the comment below describes. A caller that sets a
	 * non-default usb.lock_dir is out of reach of this harness either way. */
	const char *dir = "/tmp";
	char key[64], path[256];
	int fd;

	adapter_key(dev, key, sizeof key);
	snprintf(path, sizeof path, "%s/devourer-usb-%s.lock", dir, key);

	/* O_NOFOLLOW: the path is world-writable and predictable, so a symlink
	 * planted there must not redirect the open. UsbDeviceLock does the same. */
	fd = open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0666);
	if (fd < 0) {
		WARN("cannot open lock file %s (%s) - proceeding without "
		    "exclusivity", path, strerror(errno));
		return -1;
	}
	if (flock(fd, LOCK_EX | LOCK_NB) == 0)
		return fd;
	close(fd);
	if (errno == EWOULDBLOCK || errno == EAGAIN) {
		if (err)
			*err = "adapter is already open in another process "
			       "(devourer or bringup); a second opener would wedge it "
			       "beyond SIGKILL";
		return -2;
	}
	WARN("cannot lock %s (%s) - proceeding without exclusivity",
	    path, strerror(errno));
	return -1;
}
#endif /* !_WIN32 */

static libusb_device_handle *open_selected(struct mt7612u_dev *d,
                                           libusb_context *ctx, const char *sel,
                                           const char **err)
{

	libusb_device **list = NULL;
	libusb_device_handle *h = NULL;
	ssize_t n = libusb_get_device_list(ctx, &list);
	int matches = 0;

	if (n < 0) {
		if (err) *err = "libusb_get_device_list failed";
		return NULL;
	}

	for (ssize_t i = 0; i < n; i++) {
		struct libusb_device_descriptor desc;
		uint8_t ports[8];
		char id[32];
		int np, off;

		if (libusb_get_device_descriptor(list[i], &desc))
			continue;
		if (desc.idVendor != MT7612U_VID || desc.idProduct != MT7612U_PID)
			continue;

		np = libusb_get_port_numbers(list[i], ports, sizeof ports);
		off = snprintf(id, sizeof id, "%u", libusb_get_bus_number(list[i]));
		for (int j = 0; j < np && off > 0 && off < (int)sizeof id; j++)
			off += snprintf(id + off, sizeof id - (size_t)off, "%s%u",
			                j ? "." : "-", ports[j]);

		if (!sel || !*sel) {
			LOG("MT7612U at %s%s", id, matches ? "" : "  <- selected (first)");
		} else if (!strcmp(sel, id)) {
			LOG("MT7612U at %s  <- selected", id);
		} else {
			char idx[8];

			snprintf(idx, sizeof idx, "%d", matches);
			if (strcmp(sel, idx)) { matches++; continue; }
			LOG("MT7612U at %s  <- selected by index %d", id, matches);
		}

		if (!h) {
			int lk = lock_adapter(list[i], err);

			if (lk == -2) {          /* held by someone else */
				libusb_free_device_list(list, 1);
				return NULL;
			}
			d->lock_fd = lk;
			if (libusb_open(list[i], &h)) {
				/* Only mt_close() releases the lock, and a failed
				 * mt_open() never reaches it - so holding it here
				 * made the process collide with its own stale lock
				 * on the very next retry. Release what this
				 * iteration took. */
				h = NULL;
				unlock_adapter(d);
			}
		}
		matches++;
		if (h && sel && *sel)
			break;
	}

	if (matches > 1 && (!sel || !*sel))
		WARN("%d MT7612U adapters attached and no selector was given - "
		    "using the first. Pass a \"<bus>-<port>\" selector to choose "
		    "(bringup takes it from MT7612U_DEV).", matches);
	libusb_free_device_list(list, 1);
	if (!h && err)
		*err = matches ? "MT7612U found but could not be opened (try sudo)"
		               : "MT7612U not found";
	return h;
}

int mt_open(struct mt7612u_dev *d, const char **err)
{
	int rc;

	/* Both open paths init this before any register I/O; see mt_adopt(). */
	d->diag = mt_diag;
	mt76usb_state_init(d);

	if (libusb_init(&d->ctx)) { if (err) *err = "libusb_init failed"; return -1; }
	d->owns_handle = 1;

	d->h = open_selected(d, d->ctx, d->dev_selector, err);
	if (!d->h) {
		libusb_exit(d->ctx); d->ctx = NULL;
		return -1;
	}

	d->kernel_was_attached = libusb_kernel_driver_active(d->h, 0) == 1;
	if (d->kernel_was_attached) {
		rc = libusb_detach_kernel_driver(d->h, 0);
		if (rc) {
			if (err) *err = "could not detach mt76x2u";
			goto fail;
		}
		LOG("detached kernel driver from interface 0");
	}

	/* A USB port reset before claiming. Without it the chip keeps whatever
	 * FCE/DMA state the previous run left behind, and the next firmware
	 * upload times out mid-chunk - reproducible after a few init cycles.
	 * devourer does the same thing on open for the same reason. */
	rc = libusb_reset_device(d->h);
	if (rc == LIBUSB_ERROR_NOT_FOUND) {
		/* Re-enumerated under a new address: reopen and re-detach. */
		libusb_close(d->h);
		mt_usleep(200000);
		d->h = open_selected(d, d->ctx, d->dev_selector, NULL);
		if (!d->h) {
			if (err) *err = "device vanished after USB reset";
			libusb_exit(d->ctx); d->ctx = NULL;
			return -1;
		}
		if (libusb_kernel_driver_active(d->h, 0) == 1)
			libusb_detach_kernel_driver(d->h, 0);
	} else if (rc) {
		WARN("USB reset returned %s", libusb_error_name(rc));
	}

	rc = libusb_claim_interface(d->h, 0);
	if (rc) {
		if (err) *err = "could not claim interface 0 (another process using it?)";
		goto fail;
	}

	if (mt_identify(d, err)) {
		libusb_release_interface(d->h, 0);
		goto fail;
	}

	/* Shared with mt_adopt(): the wedge is a property of the device, not of
	 * how this process got hold of it. */
	mt_recover_usb(d);
	return 0;

fail:
	if (d->kernel_was_attached)
		libusb_attach_kernel_driver(d->h, 0);
	libusb_close(d->h); d->h = NULL;
	libusb_exit(d->ctx); d->ctx = NULL;
	return -1;
}

void mt_close(struct mt7612u_dev *d)
{
	/* Terminal teardown, and the single place io_lock is released: callers
	 * do their last register I/O (mt_mac_stop) before mt_close, and mt_close
	 * itself takes no lock.  Guarded, so it is a no-op if open never got far
	 * enough to init it.  Covers mt7612u_close() and bring_up()'s fail path;
	 * the two open-failure returns that bypass mt_close destroy it directly. */
	mt76usb_state_destroy(d);
	if (d->wrlog) { fclose(d->wrlog); d->wrlog = NULL; }
	if (d->mculog) { fclose(d->mculog); d->mculog = NULL; }
	if (d->transfers_stranded) {
		/* Deliberately leaks the handle and context. Transfers submitted
		 * on them are still owned by libusb with no event thread left to
		 * complete them; releasing the interface or closing underneath
		 * that is undefined, and a leaked handle on a process that is
		 * already tearing down is the cheaper failure. */
		ERR("close: transfers still owned by libusb - leaking the USB "
		    "handle and context rather than closing underneath them");
		d->h = NULL;
		d->ctx = NULL;
		unlock_adapter(d);
		return;
	}
	if (d->h) {
		if (d->owns_handle) {
			libusb_release_interface(d->h, 0);
			if (d->kernel_was_attached && !d->keep_detached) {
				if (libusb_attach_kernel_driver(d->h, 0) == 0)
					LOG("reattached kernel driver");
			}
			libusb_close(d->h);
		}
		d->h = NULL;
	}
	if (d->ctx && d->owns_handle) libusb_exit(d->ctx);
	d->ctx = NULL;
	unlock_adapter(d);
}

/* --- public lifecycle helpers that belong with the transport --- */

void mt7612u_keep_detached(struct mt7612u_dev *d, int keep)
{
	if (d) d->keep_detached = keep;
}

uint32_t mt7612u_asic_version(const struct mt7612u_dev *d)
{
	return d ? d->rev : 0;
}

const uint8_t *mt7612u_mac_addr(const struct mt7612u_dev *d)
{
	return d ? d->macaddr : NULL;
}
