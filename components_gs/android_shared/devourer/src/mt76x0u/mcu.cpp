/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * In-band MCU transport. Requests go out on EP 8 wrapped in the same 4-byte
 * TXINFO header as data frames (DPORT = CPU_TX_PORT, TYPE_CMD); responses come
 * back on EP 5 and are matched on the 4-bit sequence number.
 * Ported from mt76/mt76x02_usb_mcu.c and mt76x2/mcu.c; copied from
 * src/mt7612u/mcu.cpp, since mt76x0 uses the same mt76x02 MCU plane (the
 * kernel's mt76x0u calls the same mt76x02u_mcu_* functions). The measurements
 * quoted below were taken on the MT7612U.
 */
#include <string.h>
#include "internal.h"

#define MCU_RESP_URB_SIZE 1024
#define MCU_MSG_MAX       192   /* MT_INBAND_PACKET_MAX_LEN */

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xff; p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int mcu_wait_resp(struct mt76x0u_dev *d, uint8_t seq, int cmd, int len,
                         uint32_t arg0)
{
	uint8_t buf[MCU_RESP_URB_SIZE];
	int got, rc;
	int ep4_reads = 64;	/* one drain budget for the whole command */
	size_t ep4_last = 1;	/* bytes the previous drain moved (1 = none yet) */

	/* Ten reads of 300 ms, not five.  Measured (MT7612U) on 2-1 with a peer 20 cm
	 * away saturating the channel: the MCU answered every command, but
	 * seconds late - seven calibrations in a row timed out at 1.5 s and
	 * their nine replies then arrived together.  mt76's own budget is the
	 * same five reads; it is not enough for this part under RF load.
	 * That signature matches the parked-EP-4 stall drained below, so it is
	 * probably the same mechanism; the budget is left at ten reads because
	 * five has not been re-measured with the drain in place. */
	/* A reply with another sequence number is a predecessor's that landed
	 * after its own wait gave up - the pre-send drain cannot prove none is
	 * still in flight, only that none was queued for 5 ms. It is discarded
	 * without spending one of the ten reads, up to a bound, so a late reply
	 * cannot run this command out of its wait. */
	int late = 0;
	for (int i = 0; i < 10; i++) {
		rc = mt0_bulk(d, MT_EP_IN_CMD_RESP, buf, sizeof buf, &got, 300);
		if (rc == LIBUSB_ERROR_TIMEOUT) {
			/* Data parked in EP 4 holds back this EP 5 reply too
			 * (src/mt7612u/CLAUDE.md, "MCU replies and EP 4"). Drain it
			 * on a timeout - again on a later one only if the previous
			 * drain found data (the channel can refill EP 4 while the
			 * MCU works) - all drains of one command sharing one 64-read
			 * budget, as a single drain had. The reply phase
			 * therefore waits under io_lock for at most 26 reply reads of
			 * 300 ms (the ten, plus up to 16 discarded late replies) and 64
			 * drain reads of 10 ms: about 8.5 s of configured timeouts. The
			 * send, any stale-reply drain before it and a stuck transfer's
			 * cancel wait come on top. It drains
			 * only while nobody else reads EP 4: an RX ring or a
			 * synchronous drainer owns what arrives there. io_lock is
			 * held from this check through the drain, and both claim
			 * EP 4 under it, so neither can start in between. */
			if (ep4_reads > 0 && ep4_last &&
			    d->ep4_owner.load(std::memory_order_acquire) == MT_EP4_NONE) {
				size_t n = mt0_rx_flush(d, &ep4_reads);

				ep4_last = n;
				if (n)
					LOG("mcu wait: drained %zu B from EP 4 (cmd %d len %d "
					    "arg0 0x%08x)", n, cmd, len, (unsigned)arg0);
			}
			continue;
		}
		if (rc) {
			ERR("mcu resp bulk: %s", libusb_error_name(rc));
			goto unanswered;
		}
		if (got < 4)
			continue;

		uint32_t rxfce = get_le32(buf);
		if (FIELD_GET(MT_RX_FCE_INFO_CMD_SEQ, rxfce) == seq &&
		    FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, rxfce) == MT_EVT_CMD_DONE) {
			/* A CMD_RANDOM_READ reply carries the values between the
			 * info word and a 4-byte trailer (the kernel parses
			 * data + 4, len - 8). Unlike mt76x02u_mcu_wait_resp(),
			 * which fills the pairs from ANY reply it reads, only the
			 * reply that matched this command's sequence number is
			 * trusted: a stale reply must not supply the values. */
			if (d->rp) {
				if (mt0_mcu_parse_rp(buf + 4, got - 8, d->rp_base,
				                     d->rp, d->rp_len)) {
					ERR("mcu random read: reply of %d B does not "
					    "match the %d registers asked for", got,
					    d->rp_len);
					return -1;
				}
				d->rp_filled = 1;
			}
			return 0;
		}
		if (late++ < 16) {
			WARN("mcu: discarding a late reply evt=%u seq=%u (want %u)",
			     FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, rxfce),
			     FIELD_GET(MT_RX_FCE_INFO_CMD_SEQ, rxfce), seq);
			i--;
			continue;
		}
		ERR("mcu resp mismatch: evt=%u seq=%u (want %u)",
		    FIELD_GET(MT_RX_FCE_INFO_EVT_TYPE, rxfce),
		    FIELD_GET(MT_RX_FCE_INFO_CMD_SEQ, rxfce), seq);
	}
	ERR("mcu command timed out waiting for response");
unanswered:
	/* Giving up leaves the reply outstanding: it can still land on EP 5 and be
	 * read as the next command's.  Arm the drain in mt0_mcu_send() - both exits
	 * here are that case, and arming it is what lets the drain stay off the
	 * healthy path entirely. */
	d->mcu_stale_pending = 1;
	return -1;
}

int mt0_mcu_send(struct mt76x0u_dev *d, int cmd, const void *data, int len,
                int wait_resp)
{
	uint8_t buf[4 + MCU_MSG_MAX + 8];
	int mcu_rc;
	uint8_t seq = 0;
	uint32_t info;
	int pad, total, rc;

	if (len > MCU_MSG_MAX) { ERR("mcu payload %d too long", len); return -1; }

	/* Send and response are one transaction: the 4-bit sequence number and
	 * the EP 5 reply belong together.  the MT7612U PHY tick runs on the caller's
	 * thread so nothing contends today, but a consumer that drives the tick
	 * from a second thread would otherwise steal its own responses - the
	 * failure reads as "mcu resp mismatch ... (want 1)". */
	d->io_lock.lock();

	/* Drain replies nobody collected before sending, but only when one is
	 * actually outstanding.  A reply that lands after mcu_wait_resp() gave up
	 * stays queued on EP 5, so the next command reads its predecessor's reply,
	 * mismatches, times out (~1.5 s) and leaves one more stale reply behind -
	 * the channel then never resyncs.  Seen as "mcu resp mismatch: evt=0
	 * seq=10..14 (want 15)" cascading through every 1 Hz tick.
	 *
	 * Gated on mcu_stale_pending rather than run before every command: with an
	 * empty queue the 5 ms read is a guaranteed LIBUSB_ERROR_TIMEOUT, and it
	 * would be paid by all of them - the 3-6 inside each MT7612U mt_set_channel_ex(),
	 * fast retune included, and the no-wait commands that never produce a reply
	 * at all - putting +15-30 ms on every hop to drain nothing.  Zero cost when
	 * healthy, unchanged protection when not.
	 *
	 * The loop exits when the queue is empty (a 5 ms read returns nothing);
	 * observed depth is ~5, but the cap is generous so a deeper transient is
	 * fully drained rather than leaving a straggler that re-desyncs the next
	 * command.  Hitting the cap means the queue is still non-empty - a real
	 * fault, warned distinctly, and the flag stays armed so the next command
	 * drains again rather than reading a straggler as its own reply. */
	if (d->mcu_stale_pending) {
		uint8_t stale[MCU_RESP_URB_SIZE];
		int n = 0, got;

		int drained_clean = 0;

		while (n < 64) {
			int brc = mt0_bulk(d, MT_EP_IN_CMD_RESP, stale, sizeof stale,
			                  &got, 5);

			/* A timeout is the only exit that PROVES the queue is empty.
			 * Exiting on a short packet says nothing about what is still
			 * behind it, so it must not disarm the drain - the old
			 * unconditional version retried on the next command, and
			 * dropping the flag there would lose that protection for
			 * good. */
			if (brc == LIBUSB_ERROR_TIMEOUT) { drained_clean = 1; break; }
			if (brc || got < 4)
				break;
			n++;
		}
		if (n == 64) {
			WARN("MCU reply queue still draining at the cap before cmd %d - "
			     "the response channel may be desynced", cmd);
		} else if (drained_clean) {
			d->mcu_stale_pending = 0;
			if (n)
				WARN("drained %d stale MCU repl%s before cmd %d", n,
				     n == 1 ? "y" : "ies", cmd);
		}
	}

	if (wait_resp) {
		seq = ++d->mcu_seq & 0xf;
		if (!seq)
			seq = ++d->mcu_seq & 0xf;
	}

	/* TXINFO: LEN is the payload rounded to 4, computed before the header
	 * is prepended - matching mt76x02u_skb_dma_info(). */
	info = FIELD_PREP(MT_TXD_INFO_LEN, (uint32_t)((len + 3) & ~3)) |
	       FIELD_PREP(MT_TXD_INFO_DPORT, CPU_TX_PORT) |
	       FIELD_PREP(MT_MCU_MSG_CMD_SEQ, seq) |
	       FIELD_PREP(MT_MCU_MSG_CMD_TYPE, (uint32_t)cmd) |
	       MT_MCU_MSG_TYPE_CMD;

	put_le32(buf, info);
	memcpy(buf + 4, data, len);
	/* pad the (header + payload) to 4, then a 4-byte zero terminator */
	pad = (((4 + len) + 3) & ~3) + 4 - (4 + len);
	memset(buf + 4 + len, 0, pad);
	total = 4 + len + pad;

	if (d->mculog) {
		fprintf(d->mculog, "cmd=%-2d seq=%u len=%d payload=", cmd, seq, len);
		for (int i = 0; i < len; i++)
			fprintf(d->mculog, "%02x", buf[4 + i]);
		fputc('\n', d->mculog);
	}

	rc = mt0_bulk(d, MT_EP_OUT_INBAND_CMD, buf, total, NULL, 500);
	if (rc) {
		ERR("mcu cmd %d bulk out: %s", cmd, libusb_error_name(rc));
		/* A failed OUT does not mean the MCU never saw it: a timeout that
		 * still delivered, or a stall after the data stage, both leave a
		 * reply that can land on EP 5 with nothing waiting for it.  This
		 * is the third way a command goes unanswered, so it arms the
		 * drain like the two in mcu_wait_resp(). */
		d->mcu_stale_pending = 1;
		d->io_lock.unlock();
		return -1;
	}

	mcu_rc = wait_resp ? mcu_wait_resp(d, seq, cmd, len,
	                                   len >= 4 ? get_le32((const uint8_t *)data) : 0u)
	                   : 0;
	d->io_lock.unlock();
	return mcu_rc;
}

int mt0_mcu_function_select(struct mt76x0u_dev *d, int func, uint32_t val)
{
	uint8_t msg[8];
	put_le32(msg, (uint32_t)func);
	put_le32(msg + 4, val);
	/* Q_SELECT is the one function mt76 does not wait on. */
	const int rc = mt0_mcu_send(d, CMD_FUN_SET_OP, msg, sizeof msg,
	                            func != Q_SELECT);
	if (func == Q_SELECT && rc == 0)
		d->q_selected = 1;
	return rc;
}

int mt0_mcu_set_radio_state(struct mt76x0u_dev *d, int on)
{
	uint8_t msg[8];
	put_le32(msg, on ? RADIO_ON : RADIO_OFF);
	put_le32(msg + 4, 0);
	return mt0_mcu_send(d, CMD_POWER_SAVING_OP, msg, sizeof msg, 0);
}

int mt0_mcu_calibrate(struct mt76x0u_dev *d, int type, uint32_t param)
{
	uint8_t msg[8];
	put_le32(msg, (uint32_t)type);
	put_le32(msg + 4, param);
	return mt0_mcu_send(d, CMD_CALIBRATION_OP, msg, sizeof msg, 1);
}

/* --- register pairs (mt76x02u_mcu_wr_rp / rd_rp, mt76u_req_*_rp) --------- */

int mt0_mcu_pack_rp(uint8_t *out, uint32_t base,
                    const struct mt0_reg_pair *pairs, int n)
{
	for (int i = 0; i < n; i++) {
		put_le32(out + 8 * i, base + pairs[i].reg);
		put_le32(out + 8 * i + 4, pairs[i].value);
	}
	return 8 * n;
}

int mt0_mcu_parse_rp(const uint8_t *payload, int len, uint32_t base,
                     struct mt0_reg_pair *pairs, int n)
{
	/* The kernel only WARNs on a count or address mismatch and uses the
	 * values anyway; a register read that cannot say which register it
	 * read is refused here instead. */
	if (len < 0 || len / 8 != n)
		return -1;
	for (int i = 0; i < n; i++)
		if (get_le32(payload + 8 * i) - base != pairs[i].reg)
			return -1;
	for (int i = 0; i < n; i++)
		pairs[i].value = get_le32(payload + 8 * i + 4);
	return 0;
}

/* The MCU path needs the firmware up AND Q_SELECT sent; see q_selected. */
static int rp_mcu_ready(struct mt76x0u_dev *d, const char *what)
{
	if (!d->q_selected) {
		ERR("%s before Q_SELECT: refused (CMD_RANDOM_READ is measured to "
		    "time out on an MT7610U when it goes first)", what);
		return 0;
	}
	return 1;
}

int mt0_mcu_wr_rp(struct mt76x0u_dev *d, uint32_t base,
                  const struct mt0_reg_pair *pairs, int n)
{
	if (n <= 0)
		return 0;
	if (!d->mcu_running) {
		/* mt76u_req_wr_rp: plain register writes at base + reg. */
		const unsigned before = mt0_io_errors(d);
		for (int i = 0; i < n; i++)
			mt0_wr(d, base + pairs[i].reg, pairs[i].value);
		return mt0_io_errors(d) == before ? 0 : -1;
	}
	if (!rp_mcu_ready(d, "random write"))
		return -1;
	/* Chunks of MT0_RP_MAX_PER_CMD; like the kernel, only the last one
	 * waits for its reply (cnt == n in the recursion there). */
	while (n > 0) {
		uint8_t msg[MT0_RP_MAX_PER_CMD * 8];
		const int cnt = n < MT0_RP_MAX_PER_CMD ? n : MT0_RP_MAX_PER_CMD;
		const int len = mt0_mcu_pack_rp(msg, base, pairs, cnt);

		if (mt0_mcu_send(d, CMD_RANDOM_WRITE, msg, len, cnt == n))
			return -1;
		pairs += cnt;
		n -= cnt;
	}
	return 0;
}

int mt0_mcu_rd_rp(struct mt76x0u_dev *d, uint32_t base,
                  struct mt0_reg_pair *pairs, int n)
{
	if (n <= 0)
		return 0;
	if (!d->mcu_running) {
		/* mt76u_req_rd_rp: plain register reads at base + reg. */
		for (int i = 0; i < n; i++) {
			uint32_t v;
			if (mt0_rr_chk(d, base + pairs[i].reg, &v))
				return -1;
			pairs[i].value = v;
		}
		return 0;
	}
	if (n > MT0_RP_MAX_PER_CMD) {
		ERR("random read of %d registers: one command carries at most %d",
		    n, MT0_RP_MAX_PER_CMD);
		return -1;
	}
	if (!rp_mcu_ready(d, "random read"))
		return -1;

	uint8_t msg[MT0_RP_MAX_PER_CMD * 8];
	const int len = mt0_mcu_pack_rp(msg, base, pairs, n);

	/* io_lock is recursive and mt0_mcu_send() takes it too: holding it
	 * here makes "publish rp, send, collect, retract rp" one transaction,
	 * so no other command's reply can be parsed into these pairs. */
	d->io_lock.lock();
	d->rp = pairs;
	d->rp_len = n;
	d->rp_base = base;
	d->rp_filled = 0;
	int rc = mt0_mcu_send(d, CMD_RANDOM_READ, msg, len, 1);
	if (rc == 0 && !d->rp_filled)
		rc = -1;
	d->rp = NULL;
	d->rp_len = 0;
	d->io_lock.unlock();
	return rc;
}

int mt0_rf_wr(struct mt76x0u_dev *d, uint32_t offset, uint8_t val)
{
	const struct mt0_reg_pair pair = { offset, val };

	if (!d->mcu_running) {
		/* The kernel WARNs here (mt76x0_rf_wr): on USB the RF block is
		 * only reachable through the MCU. */
		ERR("RF write 0x%x with the MCU not running", (unsigned)offset);
		return -1;
	}
	return mt0_mcu_wr_rp(d, MT_MCU_MEMMAP_RF, &pair, 1);
}

int mt0_rf_rr(struct mt76x0u_dev *d, uint32_t offset)
{
	struct mt0_reg_pair pair = { offset, 0 };

	if (!d->mcu_running) {
		ERR("RF read 0x%x with the MCU not running", (unsigned)offset);
		return -1;
	}
	if (mt0_mcu_rd_rp(d, MT_MCU_MEMMAP_RF, &pair, 1))
		return -1;
	return (int)(pair.value & 0xff);
}
