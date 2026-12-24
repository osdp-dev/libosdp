/*
 * Copyright (c) 2026 Siddharth Chandrasekaran <sidcha@osdp.dev>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file Secure channel policy: which key a device is willing to use, and what
 * it tells the world about it. These are setup-time and first-packet
 * decisions, so each case builds its own context rather than sharing one.
 */

#include "test.h"

extern uint16_t test_osdp_compute_crc16(const uint8_t *buf, size_t len);
extern enum osdp_cp_state_e test_get_next_err_state(struct osdp_pd *);

#define SCP_ADDR 101

/* osdp_phy.c keeps PKT_CONTROL_* private; mirror the two bits we frame with. */
#define SCP_CTRL_CRC 0x04
#define SCP_CTRL_SCB 0x08

static const uint8_t scp_scbk[16] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
};

/* --- one-shot mock channel, both RX shapes --- */

#define SCP_BUF_MAX 256

static uint8_t scp_rx[SCP_BUF_MAX];
static int scp_rx_len;
static uint8_t scp_tx[SCP_BUF_MAX];
static int scp_tx_len;

static void scp_channel_reset(void)
{
	scp_rx_len = 0;
	scp_tx_len = 0;
	memset(scp_rx, 0, sizeof(scp_rx));
	memset(scp_tx, 0, sizeof(scp_tx));
}

static int scp_send(void *data, uint8_t *buf, int len)
{
	ARG_UNUSED(data);
	if (len > SCP_BUF_MAX) {
		len = SCP_BUF_MAX;
	}
	memcpy(scp_tx, buf, len);
	scp_tx_len = len;
	return len;
}

#ifndef OPT_OSDP_RX_ZERO_COPY
static int scp_recv(void *data, uint8_t *buf, int max_len)
{
	int len = scp_rx_len;

	ARG_UNUSED(data);
	if (len == 0) {
		return 0;
	}
	if (len > max_len) {
		len = max_len;
	}
	memcpy(buf, scp_rx, len);
	scp_rx_len = 0;
	return len;
}
#else
static int scp_recv_pkt(void *data, const uint8_t **buf, int *max_len)
{
	ARG_UNUSED(data);
	if (scp_rx_len == 0) {
		return -1;
	}
	*buf = scp_rx;
	*max_len = scp_rx_len;
	return 0;
}

static void scp_release_pkt(void *data, const uint8_t *buf)
{
	ARG_UNUSED(data);
	ARG_UNUSED(buf);
	scp_rx_len = 0;
}
#endif /* OPT_OSDP_RX_ZERO_COPY */

static void scp_flush(void *data)
{
	ARG_UNUSED(data);
}

static void scp_fill_channel(struct osdp_channel *chn)
{
	memset(chn, 0, sizeof(*chn));
	chn->send = scp_send;
	chn->flush = scp_flush;
#ifndef OPT_OSDP_RX_ZERO_COPY
	chn->recv = scp_recv;
#else
	chn->recv_pkt = scp_recv_pkt;
	chn->release_pkt = scp_release_pkt;
#endif
}

/* --- device builders --- */

static struct osdp_pd_cap scp_cap[] = {
	{ OSDP_PD_CAP_READER_LED_CONTROL, 1, 1 },
	{ -1, -1, -1 }
};

static void scp_fill_pd_info(osdp_pd_info_t *info, const uint8_t *scbk,
			     uint32_t flags)
{
	memset(info, 0, sizeof(*info));
	info->address = SCP_ADDR;
	info->baud_rate = 9600;
	info->flags = flags;
	info->id.version = 1;
	info->id.model = 153;
	info->id.vendor_code = 31337;
	info->id.serial_number = 0x01020304;
	info->id.firmware_version = 0x0A0B0C0D;
	info->cap = scp_cap;
	info->scbk = scbk;
}

static struct osdp *scp_pd_setup(const uint8_t *scbk, uint32_t flags)
{
	struct osdp_channel chn;
	osdp_pd_info_t info;

	scp_channel_reset();
	scp_fill_channel(&chn);
	scp_fill_pd_info(&info, scbk, flags);
	return (struct osdp *)osdp_pd_setup(&chn, &info);
}

/* --- wire helpers --- */

/*
 * Frame a CP->PD command by hand so the security block and sequence number
 * are ours to choose. Layout per osdp_phy.c: [MARK] SOM ADDR LEN_LSB LEN_MSB
 * CTRL [SB] CMD [DATA] CRC.
 */
static int scp_build_cmd(uint8_t seq, const uint8_t *sb, int sb_len,
			 uint8_t cmd_id, const uint8_t *data, int data_len,
			 uint8_t *out)
{
	int len = 0, pkt_len, body;
	bool use_mark = !IS_ENABLED(OPT_OSDP_SKIP_MARK_BYTE);
	uint16_t crc16;

	pkt_len = 5 + sb_len + 1 + data_len + 2;
	if (use_mark) {
		out[len++] = 0xff;
	}
	body = len;
	out[len++] = 0x53;
	out[len++] = SCP_ADDR;
	out[len++] = pkt_len & 0xff;
	out[len++] = (pkt_len >> 8) & 0xff;
	out[len++] = (seq & 0x03) | SCP_CTRL_CRC | (sb_len ? SCP_CTRL_SCB : 0);
	if (sb_len) {
		memcpy(out + len, sb, sb_len);
		len += sb_len;
	}
	out[len++] = cmd_id;
	if (data_len) {
		memcpy(out + len, data, data_len);
		len += data_len;
	}
	crc16 = test_osdp_compute_crc16(out + body, len - body);
	out[len++] = crc16 & 0xff;
	out[len++] = (crc16 >> 8) & 0xff;
	return len;
}

static void scp_exchange(struct osdp *ctx, const uint8_t *pkt, int len)
{
	int i;

	memcpy(scp_rx, pkt, len);
	scp_rx_len = len;
	scp_tx_len = 0;
	for (i = 0; i < 4 && scp_tx_len == 0; i++) {
		osdp_pd_refresh((osdp_t *)ctx);
	}
}

/*
 * Offset of the reply ID byte in a captured TX frame. The mark byte and the
 * security block are both conditional, so ask phy rather than guessing -- the
 * zero-copy lane frames without a mark.
 */
static int scp_reply_off(struct osdp_pd *pd)
{
	return osdp_phy_packet_get_data_offset(pd, scp_tx);
}

static uint8_t scp_reply_byte(struct osdp_pd *pd, int n)
{
	int off = scp_reply_off(pd) + n;

	return (scp_tx_len > off) ? scp_tx[off] : 0;
}

/* --- cases --- */

/*
 * Inject one hand-framed CP->PD packet while a secure session is active and
 * return the PD's reply-ID byte. Sequence checking is disabled so the test
 * isolates the security-block policy from the rolling sequence number.
 */
static uint8_t sc_active_inject(const uint8_t *sb, int sb_len, uint8_t cmd_id,
				const uint8_t *data, int data_len)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	uint8_t pkt[SCP_BUF_MAX], reply;
	struct osdp_pd *pd;
	int len;

	pd = osdp_to_pd(ctx, 0);
	sc_activate(pd);
	pd->sc_tstamp = osdp_millis_now();
	SET_FLAG(pd, PD_FLAG_SKIP_SEQ_CHECK);
	len = scp_build_cmd(1, sb, sb_len, cmd_id, data, data_len, pkt);
	scp_exchange(ctx, pkt, len);
	reply = scp_reply_byte(pd, 0);
	osdp_pd_teardown((osdp_t *)ctx);
	return reply;
}

/*
 * v2.2 D.1.4: once a session is up, every message must carry a MAC (SCS_15+).
 * A command wrapped in a handshake-only SCS type (<= SCS_14) is not MAC'd, so
 * accepting it would let a peer execute an unauthenticated command by simply
 * relabelling the security block. CMD_POLL is answered by the library itself
 * (no app callback), so a REPLY_ACK here means the command executed.
 */
static bool sc_active_rejects_command_under_scs11(void)
{
	const uint8_t sb[] = { 2, SCS_11 };

	return sc_active_inject(sb, sizeof(sb), CMD_POLL, NULL, 0) == REPLY_NAK;
}

/*
 * The flip side: a genuine CMD_CHLNG restarts the connection sequence and the
 * spec allows it at any time, so the new policy must not reject SCS_11 when it
 * actually carries the challenge. A keyed, capable PD answers with CCRYPT.
 */
static bool sc_active_allows_chlng_restart_under_scs11(void)
{
	const uint8_t sb[] = { 3, SCS_11, 1 }; /* select SCBK */
	const uint8_t rnd[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

	return sc_active_inject(sb, sizeof(sb), CMD_CHLNG, rnd, sizeof(rnd)) ==
	       REPLY_CCRYPT;
}

static bool unusable_main_key_is_treated_as_absent(const uint8_t *scbk)
{
	struct osdp *ctx = scp_pd_setup(scbk, 0);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = !sc_is_capable(pd) && !is_install_mode(pd) &&
	     ISSET_FLAG(pd, PD_FLAG_SC_DISABLED);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool scbk_d_main_key_is_treated_as_absent(void)
{
	static const uint8_t scbk_d[16] = { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35,
					    0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B,
					    0x3C, 0x3D, 0x3E, 0x3F };

	return unusable_main_key_is_treated_as_absent(scbk_d);
}

static bool zero_main_key_is_treated_as_absent(void)
{
	static const uint8_t zeros[16] = { 0 };

	return unusable_main_key_is_treated_as_absent(zeros);
}

/* A key alone must not imply install mode -- that was the old behaviour. */
static bool keyed_pd_is_not_in_install_mode(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_is_capable(pd) && !is_install_mode(pd);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* The PDCAP reply must carry the level-0 entity, not omit it. */
static bool keyless_pd_pdcap_reports_no_comsec(void)
{
	struct osdp *ctx = scp_pd_setup(NULL, 0);
	const uint8_t reply_type = 0;
	struct osdp_pd *pd;
	uint8_t pkt[SCP_BUF_MAX];
	int len, i, off;
	bool seen = false, ok = false;

	if (!ctx) {
		return false;
	}
	/* CMD_CAP carries one reply-type byte */
	len = scp_build_cmd(0, NULL, 0, CMD_CAP, &reply_type, 1, pkt);
	scp_exchange(ctx, pkt, len);
	pd = osdp_to_pd(ctx, 0);
	if (scp_reply_byte(pd, 0) != REPLY_PDCAP) {
		goto out;
	}
	off = scp_reply_off(pd) + 1;
	for (i = off; i + 2 < scp_tx_len - 2; i += 3) {
		if (scp_tx[i] == OSDP_PD_CAP_COMMUNICATION_SECURITY) {
			seen = true;
			ok = (scp_tx[i + 1] == 0);
			break;
		}
	}
	ok = ok && seen;
out:
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool chlng_reply_is(const uint8_t *scbk, uint32_t flags, bool asks_scbkd,
			   uint8_t want_reply, uint8_t want_nak)
{
	struct osdp *ctx = scp_pd_setup(scbk, flags);
	/* SEC_BLK_DATA[0] of SCS_11 selects the key: 0 SCBK-D, 1 SCBK */
	const uint8_t sb[] = { 3, SCS_11, asks_scbkd ? 0 : 1 };
	const uint8_t rnd[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	struct osdp_pd *pd;
	uint8_t pkt[SCP_BUF_MAX];
	int len;
	bool ok;

	if (!ctx) {
		return false;
	}
	len = scp_build_cmd(0, sb, sizeof(sb), CMD_CHLNG, rnd, sizeof(rnd),
			    pkt);
	scp_exchange(ctx, pkt, len);
	pd = osdp_to_pd(ctx, 0);
	ok = scp_reply_byte(pd, 0) == want_reply &&
	     (want_nak == 0 || scp_reply_byte(pd, 1) == want_nak);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool keyless_pd_naks_chlng(void)
{
	return chlng_reply_is(NULL, 0, true, REPLY_NAK, OSDP_PD_NAK_SC_UNSUP);
}

static bool install_mode_pd_answers_chlng(void)
{
	return chlng_reply_is(NULL, OSDP_FLAG_INSTALL_MODE, true, REPLY_CCRYPT,
			      0);
}

static const uint8_t keyless_rnd_a[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };

/*
 * Run a real-key CHLNG against an install-mode PD set up with `scbk`, which
 * is NULL or a key setup drops as unusable. On a CCRYPT, fill zero_cp with
 * the handshake a CP holding the all-zero key would compute from that reply,
 * and copy out the cryptogram the PD actually sent.
 */
static struct osdp *keyless_real_key_chlng(const uint8_t *scbk,
					   struct osdp_pd *zero_cp,
					   uint8_t *pd_cryptogram)
{
	struct osdp *ctx = scp_pd_setup(scbk, OSDP_FLAG_INSTALL_MODE);
	const uint8_t sb[] = { 3, SCS_11, 1 };
	struct osdp_pd *pd;
	uint8_t pkt[SCP_BUF_MAX];
	int len, off;

	if (!ctx) {
		return NULL;
	}
	pd = osdp_to_pd(ctx, 0);
	SET_FLAG(pd, PD_FLAG_SKIP_SEQ_CHECK);
	len = scp_build_cmd(0, sb, sizeof(sb), CMD_CHLNG, keyless_rnd_a,
			    sizeof(keyless_rnd_a), pkt);
	scp_exchange(ctx, pkt, len);
	if (scp_reply_byte(pd, 0) != REPLY_CCRYPT) {
		osdp_pd_teardown((osdp_t *)ctx);
		return NULL;
	}
	/* REPLY_CCRYPT data: cUID[8] RND.B[8] cryptogram[16] */
	off = scp_reply_off(pd) + 1;
	memcpy(pd_cryptogram, scp_tx + off + 16, 16);

	memset(zero_cp, 0, sizeof(*zero_cp));
	osdp_sc_setup(zero_cp);
	memcpy(zero_cp->sc.cp_random, keyless_rnd_a, 8);
	memcpy(zero_cp->sc.pd_random, scp_tx + off + 8, 8);
	osdp_compute_session_keys(zero_cp);
	osdp_compute_pd_cryptogram(zero_cp);
	osdp_compute_cp_cryptogram(zero_cp);
	return ctx;
}

static bool keyless_scrypt_is_refused(struct osdp *ctx, const uint8_t *crypt)
{
	const uint8_t sb[] = { 3, SCS_13, 1 };
	struct osdp_pd *pd = osdp_to_pd(ctx, 0);
	uint8_t pkt[SCP_BUF_MAX];
	int len;

	len = scp_build_cmd(1, sb, sizeof(sb), CMD_SCRYPT, crypt, 16, pkt);
	scp_exchange(ctx, pkt, len);
	return scp_reply_byte(pd, 0) == REPLY_NAK && !sc_is_active(pd);
}

/*
 * A PD in install mode with no key still answers a CHLNG for the real key:
 * the CP has to see the cryptogram mismatch the spec makes its cue to fall
 * back to SCBK-D, not a NAK it may take for "no secure channel here". The
 * answer must not be computed on the all-zero bytes the context was cleared
 * to, or a CP holding an all-zero key would match it.
 */
static bool install_mode_keyless_pd_answers_on_no_key(void)
{
	struct osdp_pd zero_cp;
	uint8_t pd_cryptogram[16];
	struct osdp *ctx =
		keyless_real_key_chlng(NULL, &zero_cp, pd_cryptogram);
	bool ok;

	if (!ctx) {
		return false;
	}
	ok = memcmp(zero_cp.sc.pd_cryptogram, pd_cryptogram, 16) != 0;
	osdp_sc_teardown(&zero_cp);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool install_mode_keyless_pd_refuses_zero_key_scrypt(void)
{
	struct osdp_pd zero_cp;
	uint8_t pd_cryptogram[16];
	struct osdp *ctx =
		keyless_real_key_chlng(NULL, &zero_cp, pd_cryptogram);
	bool ok;

	if (!ctx) {
		return false;
	}
	ok = keyless_scrypt_is_refused(ctx, zero_cp.sc.cp_cryptogram);
	osdp_sc_teardown(&zero_cp);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * The throwaway key is only as unguessable as osdp_fill_random(), which on
 * some backends is a plain PRNG. A CP that reproduced the PD's own session
 * keys must still be refused.
 */
static bool install_mode_keyless_pd_refuses_any_scrypt(void)
{
	struct osdp_pd zero_cp;
	uint8_t pd_cryptogram[16];
	struct osdp *ctx =
		keyless_real_key_chlng(NULL, &zero_cp, pd_cryptogram);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	osdp_compute_cp_cryptogram(pd);
	ok = keyless_scrypt_is_refused(ctx, pd->sc.cp_cryptogram);
	osdp_sc_teardown(&zero_cp);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * Setup drops an all-zero or SCBK-D key as unusable, but its bytes may stay
 * behind. A real-key CHLNG must still go to the throwaway key, never to
 * those bytes, and no SCRYPT may complete it.
 */
static bool install_mode_dropped_key_pd_answers_on_no_key(const uint8_t *scbk)
{
	struct osdp_pd zero_cp;
	uint8_t pd_cryptogram[16];
	struct osdp *ctx =
		keyless_real_key_chlng(scbk, &zero_cp, pd_cryptogram);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = ISSET_FLAG(pd, PD_FLAG_SC_NO_KEY) &&
	     memcmp(zero_cp.sc.pd_cryptogram, pd_cryptogram, 16) != 0;
	osdp_compute_cp_cryptogram(pd);
	ok = ok && keyless_scrypt_is_refused(ctx, pd->sc.cp_cryptogram);
	osdp_sc_teardown(&zero_cp);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool install_mode_zero_key_pd_answers_on_no_key(void)
{
	static const uint8_t zeros[16] = { 0 };

	return install_mode_dropped_key_pd_answers_on_no_key(zeros);
}

static bool install_mode_scbk_d_key_pd_answers_on_no_key(void)
{
	static const uint8_t scbk_d[16] = { 0x30, 0x31, 0x32, 0x33, 0x34, 0x35,
					    0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B,
					    0x3C, 0x3D, 0x3E, 0x3F };

	return install_mode_dropped_key_pd_answers_on_no_key(scbk_d);
}

static bool install_mode_keyed_pd_answers_real_key_chlng(void)
{
	return chlng_reply_is(scp_scbk, OSDP_FLAG_INSTALL_MODE, false,
			      REPLY_CCRYPT, 0);
}

/*
 * Send a CHLNG with key selector `sel` and report the SCS_12 data byte, and
 * whether the PD's cryptogram verifies under `scbk` (NULL for SCBK-D).
 */
static bool chlng_answered_on(struct osdp *ctx, uint8_t seq, uint8_t sel,
			      const uint8_t *scbk, uint8_t want_sb_data)
{
	const uint8_t sb[] = { 3, SCS_11, sel };
	const uint8_t rnd_a[8] = { seq, 2, 3, 4, 5, 6, 7, 8 };
	struct osdp_pd *pd = osdp_to_pd(ctx, 0);
	struct osdp_pd model;
	uint8_t pkt[SCP_BUF_MAX];
	int len, off;
	bool ok;

	len = scp_build_cmd(seq, sb, sizeof(sb), CMD_CHLNG, rnd_a,
			    sizeof(rnd_a), pkt);
	scp_exchange(ctx, pkt, len);
	if (scp_reply_byte(pd, 0) != REPLY_CCRYPT) {
		return false;
	}
	/* REPLY_CCRYPT data: cUID[8] RND.B[8] cryptogram[16] */
	off = scp_reply_off(pd);

	memset(&model, 0, sizeof(model));
	osdp_sc_setup(&model);
	if (scbk) {
		memcpy(model.sc.scbk, scbk, 16);
	} else {
		SET_FLAG(&model, PD_FLAG_SC_USE_SCBKD);
	}
	memcpy(model.sc.cp_random, rnd_a, 8);
	memcpy(model.sc.pd_random, scp_tx + off + 1 + 8, 8);
	osdp_compute_session_keys(&model);
	osdp_compute_pd_cryptogram(&model);
	ok = scp_tx[off - 1] == want_sb_data &&
	     memcmp(model.sc.pd_cryptogram, scp_tx + off + 1 + 16, 16) == 0;
	osdp_sc_teardown(&model);
	return ok;
}

/*
 * An install-mode PD answers an SCBK-D CHLNG on SCBK-D, but that choice
 * belongs to that one sequence. A later CHLNG for the real key must be
 * answered on the real key, or anyone on the bus could pin the PD to the
 * published key with a single frame.
 */
static bool scbkd_choice_does_not_outlive_its_chlng(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_INSTALL_MODE);
	bool ok;

	if (!ctx) {
		return false;
	}
	SET_FLAG(osdp_to_pd(ctx, 0), PD_FLAG_SKIP_SEQ_CHECK);
	ok = chlng_answered_on(ctx, 0, 0, NULL, 0) &&
	     chlng_answered_on(ctx, 1, 1, scp_scbk, 1) &&
	     chlng_answered_on(ctx, 2, 0, NULL, 0);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * The SCS_13 data byte selects no key: the session keys were derived from
 * the CHLNG. A zero there must not move a real-key sequence onto SCBK-D,
 * where a following KEYSET would take the install-mode path.
 */
static bool scrypt_selector_does_not_switch_key(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_INSTALL_MODE);
	const uint8_t sb[] = { 3, SCS_13, 0 };
	const uint8_t crypt[16] = { 0 };
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd *pd;
	int len;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	SET_FLAG(pd, PD_FLAG_SKIP_SEQ_CHECK);
	ok = chlng_answered_on(ctx, 0, 1, scp_scbk, 1);
	len = scp_build_cmd(1, sb, sizeof(sb), CMD_SCRYPT, crypt, sizeof(crypt),
			    pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && !sc_use_scbkd(pd);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * The key is decided only once a CHLNG is accepted. One the PD refuses, here
 * for a short RND.A, must leave the current sequence's key as it was.
 */
static bool refused_chlng_leaves_key_choice(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_INSTALL_MODE);
	const uint8_t sb[] = { 3, SCS_11, 1 };
	const uint8_t short_rnd[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd *pd;
	int len;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	SET_FLAG(pd, PD_FLAG_SKIP_SEQ_CHECK);
	ok = chlng_answered_on(ctx, 0, 0, NULL, 0);
	len = scp_build_cmd(1, sb, sizeof(sb), CMD_CHLNG, short_rnd,
			    sizeof(short_rnd), pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && scp_reply_byte(pd, 0) == REPLY_NAK && sc_use_scbkd(pd);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * Send a CHLNG at sequence 0 and work out, in `model`, the SCRYPT a CP
 * holding `scbk` (NULL for SCBK-D) answers the PD's CCRYPT with.
 */
static bool scp_chlng(struct osdp *ctx, const uint8_t *scbk,
		      struct osdp_pd *model)
{
	const uint8_t sb[] = { 3, SCS_11, scbk ? 1 : 0 };
	const uint8_t rnd_a[8] = { 8, 7, 6, 5, 4, 3, 2, 1 };
	struct osdp_pd *pd = osdp_to_pd(ctx, 0);
	uint8_t pkt[SCP_BUF_MAX];
	int len, off;

	len = scp_build_cmd(0, sb, sizeof(sb), CMD_CHLNG, rnd_a, sizeof(rnd_a),
			    pkt);
	scp_exchange(ctx, pkt, len);
	if (scp_reply_byte(pd, 0) != REPLY_CCRYPT) {
		return false;
	}
	/* REPLY_CCRYPT data: cUID[8] RND.B[8] cryptogram[16] */
	off = scp_reply_off(pd) + 1;

	memset(model, 0, sizeof(*model));
	osdp_sc_setup(model);
	if (scbk) {
		memcpy(model->sc.scbk, scbk, 16);
	} else {
		SET_FLAG(model, PD_FLAG_SC_USE_SCBKD);
	}
	memcpy(model->sc.cp_random, rnd_a, 8);
	memcpy(model->sc.pd_random, scp_tx + off + 8, 8);
	osdp_compute_session_keys(model);
	osdp_compute_cp_cryptogram(model);
	return true;
}

static int scp_build_scrypt(uint8_t seq, const struct osdp_pd *model,
			    uint8_t *pkt)
{
	const uint8_t sb[] = { 3, SCS_13, sc_use_scbkd((void *)model) ? 0 : 1 };

	return scp_build_cmd(seq, sb, sizeof(sb), CMD_SCRYPT,
			     model->sc.cp_cryptogram, 16, pkt);
}

static bool scp_scrypt_opens_session(struct osdp *ctx, uint8_t seq,
				     const struct osdp_pd *model)
{
	struct osdp_pd *pd = osdp_to_pd(ctx, 0);
	uint8_t pkt[SCP_BUF_MAX];

	scp_exchange(ctx, pkt, scp_build_scrypt(seq, model, pkt));
	return scp_reply_byte(pd, 0) == REPLY_RMAC_I && sc_is_active(pd);
}

static bool scp_scrypt_is_out_of_order(struct osdp *ctx, uint8_t seq,
				       const struct osdp_pd *model)
{
	struct osdp_pd *pd = osdp_to_pd(ctx, 0);
	uint8_t pkt[SCP_BUF_MAX];

	scp_exchange(ctx, pkt, scp_build_scrypt(seq, model, pkt));
	return scp_reply_byte(pd, 0) == REPLY_NAK &&
	       scp_reply_byte(pd, 1) == OSDP_PD_NAK_SC_COND &&
	       !sc_is_active(pd);
}

/*
 * Bring a session up the way a CP does: CHLNG at sequence 0, SCRYPT at 1,
 * then one MAC'd POLL at 2, which is how the CP shows it accepted the
 * session. `scbk` is the key the CP holds, NULL for SCBK-D. `model` is left
 * with the CP's side of the handshake.
 */
static bool sc_session_with(struct osdp *ctx, const uint8_t *scbk,
			    struct osdp_pd *model)
{
	bool use_mark = !IS_ENABLED(OPT_OSDP_SKIP_MARK_BYTE);
	struct osdp_pd *pd = osdp_to_pd(ctx, 0);
	uint8_t pkt[SCP_BUF_MAX];
	int len, body;
	uint16_t crc16;
	bool ok;

	if (!scp_chlng(ctx, scbk, model)) {
		return false;
	}
	ok = scp_scrypt_opens_session(ctx, 1, model);

	/* SOM ADDR LEN_LSB LEN_MSB CTRL SB_LEN SB_TYPE CMD MAC[4] CRC[2] */
	osdp_compute_rmac_i(model);
	len = 0;
	if (use_mark) {
		pkt[len++] = 0xff;
	}
	body = len;
	pkt[len++] = 0x53;
	pkt[len++] = SCP_ADDR;
	pkt[len++] = 14;
	pkt[len++] = 0;
	pkt[len++] = 2 | SCP_CTRL_CRC | SCP_CTRL_SCB;
	pkt[len++] = 2;
	pkt[len++] = SCS_15;
	pkt[len++] = CMD_POLL;
	osdp_compute_mac(model, 1, pkt + body, len - body);
	memcpy(pkt + len, model->sc.c_mac, 4);
	len += 4;
	crc16 = test_osdp_compute_crc16(pkt + body, len - body);
	pkt[len++] = crc16 & 0xff;
	pkt[len++] = (crc16 >> 8) & 0xff;
	osdp_sc_teardown(model);
	scp_exchange(ctx, pkt, len);
	return ok && scp_reply_byte(pd, 0) == REPLY_ACK && sc_is_active(pd);
}

static bool sc_session_on(struct osdp *ctx, const uint8_t *scbk)
{
	struct osdp_pd model;

	return sc_session_with(ctx, scbk, &model);
}

/*
 * The handshake is CHLNG, CCRYPT, SCRYPT, RMAC_I, each directly after the
 * one before. A PD that was never challenged has no session keys, only the
 * zeros its context was cleared to, so the SCRYPT those zeros work out to
 * must not open a session.
 */
static bool scrypt_before_any_chlng_is_refused(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_ENFORCE_SECURE);
	struct osdp_pd model;
	bool ok;

	if (!ctx) {
		return false;
	}
	memset(&model, 0, sizeof(model));
	osdp_compute_cp_cryptogram(&model);
	ok = scp_scrypt_is_out_of_order(ctx, 0, &model);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* The SCRYPT that opened a session belongs to that session's CHLNG. */
static bool scrypt_of_an_ended_session_is_refused(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_ENFORCE_SECURE);
	const uint8_t id_data[] = { 0 };
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd model, *pd;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_session_with(ctx, scp_scbk, &model);
	len = scp_build_cmd(0, NULL, 0, CMD_ID, id_data, sizeof(id_data), pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && !sc_is_active(pd) &&
	     scp_scrypt_is_out_of_order(ctx, 1, &model) &&
	     scp_scrypt_is_out_of_order(ctx, 0, &model);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool scrypt_after_another_command_is_refused(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	const uint8_t id_data[] = { 0 };
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd model;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	ok = scp_chlng(ctx, scp_scbk, &model);
	len = scp_build_cmd(1, NULL, 0, CMD_ID, id_data, sizeof(id_data), pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && scp_scrypt_is_out_of_order(ctx, 2, &model);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* A failed SCRYPT ends its handshake: the CP has to start a new sequence
 * (v2.2 section D.1.3.4). */
static bool chlng_is_good_for_one_scrypt(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	struct osdp_pd model, wrong, *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = scp_chlng(ctx, scp_scbk, &model);
	wrong = model;
	wrong.sc.cp_cryptogram[0] ^= 0x01;
	ok = ok && !scp_scrypt_opens_session(ctx, 1, &wrong) &&
	     scp_reply_byte(pd, 1) == OSDP_PD_NAK_SC_UNSUP &&
	     scp_scrypt_is_out_of_order(ctx, 2, &model) &&
	     scp_chlng(ctx, scp_scbk, &model) &&
	     scp_scrypt_opens_session(ctx, 1, &model);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* A SCRYPT damaged on the wire never arrived; the CP's retry completes the
 * handshake it belongs to. */
static bool damaged_scrypt_can_be_resent(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd model;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	ok = scp_chlng(ctx, scp_scbk, &model);
	len = scp_build_scrypt(1, &model, pkt);
	pkt[len - 1] ^= 0xff;
	scp_exchange(ctx, pkt, len);
	ok = ok && scp_tx_len == 0 && scp_scrypt_opens_session(ctx, 1, &model);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* An ended session's keys are destroyed (v2.2 section D.1.2); the SCBK is
 * what the next one starts from. */
static bool ended_session_leaves_only_the_scbk(void)
{
	static const uint8_t zeros[16] = { 0 };
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_session_on(ctx, scp_scbk);
	sc_deactivate(pd);
	ok = ok && memcmp(pd->sc.scbk, scp_scbk, 16) == 0 &&
	     memcmp(pd->sc.s_enc, zeros, 16) == 0 &&
	     memcmp(pd->sc.s_mac1, zeros, 16) == 0 &&
	     memcmp(pd->sc.s_mac2, zeros, 16) == 0 &&
	     memcmp(pd->sc.r_mac, zeros, 16) == 0 &&
	     memcmp(pd->sc.c_mac, zeros, 16) == 0;
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * Sequence 0 restarts the link and ends the session, and needs no key: any
 * device on the bus can send it. A PD that has had a session on its real
 * key must not then run a plaintext command, or that one frame downgrades
 * it. CMD_POLL is answered by the library itself, so an ACK here means a
 * plaintext command executed.
 */
static bool seq0_plaintext_after_real_key_session(uint8_t cmd_id,
						  uint8_t want_reply,
						  uint8_t want_nak)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd *pd;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_session_on(ctx, scp_scbk);
	len = scp_build_cmd(0, NULL, 0, cmd_id, NULL, 0, pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && scp_reply_byte(pd, 0) == want_reply &&
	     (want_reply != REPLY_NAK || scp_reply_byte(pd, 1) == want_nak);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

static bool seq0_plaintext_command_naked_after_session(void)
{
	return seq0_plaintext_after_real_key_session(CMD_POLL, REPLY_NAK,
						     OSDP_PD_NAK_SC_COND);
}

/* A CP restarting after a link loss opens with ID; that must still work. */
static bool seq0_plaintext_id_answered_after_session(void)
{
	const uint8_t id_data[] = { 0 };
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd *pd;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_session_on(ctx, scp_scbk);
	len = scp_build_cmd(0, NULL, 0, CMD_ID, id_data, sizeof(id_data), pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && scp_reply_byte(pd, 0) == REPLY_PDID;
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/*
 * A session on SCBK-D proves nothing about who is on the bus, so it leaves
 * an install-mode PD as willing to run plaintext as it was before.
 */
static bool scbkd_session_does_not_refuse_plaintext(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_INSTALL_MODE);
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd *pd;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_session_on(ctx, NULL) && sc_use_scbkd(pd);
	len = scp_build_cmd(0, NULL, 0, CMD_POLL, NULL, 0, pkt);
	scp_exchange(ctx, pkt, len);
	ok = ok && scp_reply_byte(pd, 0) == REPLY_ACK;
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* Clearing the capability after setup is the documented way to turn SC off;
 * it has to disable the channel too, not just change what we advertise. */
static bool set_capabilities_can_disable_sc(void)
{
	struct osdp_pd_cap off[] = {
		{ OSDP_PD_CAP_COMMUNICATION_SECURITY, 0, 0 },
		{ -1, -1, -1 }
	};
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = sc_is_capable(pd);
	ok = ok && osdp_pd_set_capabilities((osdp_t *)ctx, off) == 0;
	ok = ok && !sc_is_capable(pd);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* A CP may have read the capabilities by the time the PD has been refreshed,
 * so they are fixed from then on. */
static bool set_capabilities_is_refused_after_refresh(void)
{
	struct osdp_pd_cap off[] = {
		{ OSDP_PD_CAP_COMMUNICATION_SECURITY, 0, 0 },
		{ -1, -1, -1 }
	};
	struct osdp *ctx = scp_pd_setup(scp_scbk, 0);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	osdp_pd_refresh((osdp_t *)ctx);
	ok = osdp_pd_set_capabilities((osdp_t *)ctx, off) == -1;
	ok = ok && sc_is_capable(pd);
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

/* True if setting up the role with this key and these flags is refused. */
static bool setup_is_refused(bool cp, const uint8_t *scbk, uint32_t flags)
{
	struct osdp_channel chn;
	osdp_pd_info_t info;
	osdp_t *ctx;

	scp_channel_reset();
	scp_fill_channel(&chn);
	scp_fill_pd_info(&info, scbk, flags);
	if (cp) {
		ctx = osdp_cp_setup(&chn, 1, &info);
		if (ctx) {
			osdp_cp_teardown(ctx);
		}
	} else {
		ctx = osdp_pd_setup(&chn, &info);
		if (ctx) {
			osdp_pd_teardown(ctx);
		}
	}
	return ctx == NULL;
}

/*
 * ENFORCE_SECURE undertakes never to use SCBK-D and INSTALL_MODE exists only
 * to permit it, so the pair contradicts itself; it is given a valid key so a
 * refusal can only be the flag pair. ENFORCE_SECURE without a key has nothing
 * to enforce with. Both roles refuse both.
 */
static bool setup_rejects_contradictory_security(void)
{
	const uint32_t both = OSDP_FLAG_ENFORCE_SECURE | OSDP_FLAG_INSTALL_MODE;
	bool ok = true;
	int cp;

	for (cp = 0; cp <= 1; cp++) {
		if (!setup_is_refused(cp, scp_scbk, both)) {
			printf(SUB_2 "%s: ENFORCE_SECURE+INSTALL accepted\n",
			       cp ? "CP" : "PD");
			ok = false;
		}
		if (!setup_is_refused(cp, NULL, OSDP_FLAG_ENFORCE_SECURE)) {
			printf(SUB_2 "%s: keyless ENFORCE_SECURE accepted\n",
			       cp ? "CP" : "PD");
			ok = false;
		}
	}
	return ok;
}

/*
 * In install mode, a failed challenge means "try SCBK-D, the PD may be in
 * install mode too". Once a PD has answered on the configured key that
 * inference is wrong and dangerous: an attacker who fails one handshake would
 * get a session on a published key, and the CP would then hand it the real
 * SCBK.
 */
static enum osdp_cp_state_e chlng_failure_state(bool established,
						uint32_t mode_flag)
{
	struct osdp_pd pd;

	memset(&pd, 0, sizeof(pd));
	pd.state = OSDP_CP_STATE_SC_CHLNG;
	if (established) {
		SET_FLAG(&pd, PD_FLAG_SC_ESTABLISHED);
	}
	SET_FLAG(&pd, mode_flag);
	return test_get_next_err_state(&pd);
}

static bool only_install_mode_falls_back_to_scbkd(void)
{
	return chlng_failure_state(false, PD_FLAG_INSTALL_MODE) ==
		       OSDP_CP_STATE_SC_CHLNG &&
	       chlng_failure_state(false, 0) == OSDP_CP_STATE_ONLINE;
}

static bool established_pd_never_falls_back_to_scbkd(void)
{
	return chlng_failure_state(true, PD_FLAG_INSTALL_MODE) ==
		       OSDP_CP_STATE_OFFLINE &&
	       chlng_failure_state(true, 0) == OSDP_CP_STATE_OFFLINE;
}

static bool enforce_secure_still_wins_over_the_latch(void)
{
	return chlng_failure_state(true, PD_FLAG_ENFORCE_SECURE) ==
		       OSDP_CP_STATE_OFFLINE &&
	       chlng_failure_state(false, PD_FLAG_ENFORCE_SECURE) ==
		       OSDP_CP_STATE_OFFLINE;
}

static osdp_t *scp_cp_setup(const uint8_t *scbk, uint32_t flags)
{
	struct osdp_channel chn;
	osdp_pd_info_t info;

	scp_channel_reset();
	scp_fill_channel(&chn);
	scp_fill_pd_info(&info, scbk, flags);
	return osdp_cp_setup(&chn, 1, &info);
}

static int scp_modify(osdp_t *ctx, uint32_t flag, bool set)
{
	return osdp_cp_modify_flag(ctx, 0, flag, set);
}

/*
 * Every setup-time rule above can be undone from the app at any moment if the
 * runtime flag API will re-open it. Security posture is decided once.
 */
static bool modify_flag_refuses_install_mode(void)
{
	osdp_t *ctx = scp_cp_setup(scp_scbk, 0);
	bool ok;

	if (!ctx) {
		return false;
	}
	ok = scp_modify(ctx, OSDP_FLAG_INSTALL_MODE, true) == -1 &&
	     scp_modify(ctx, OSDP_FLAG_INSTALL_MODE, false) == -1;
	osdp_cp_teardown(ctx);
	return ok;
}

static bool modify_flag_refuses_clearing_enforce_secure(void)
{
	osdp_t *ctx = scp_cp_setup(scp_scbk, OSDP_FLAG_ENFORCE_SECURE);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	/* Raising an already-raised guard is fine; lowering it is not. */
	ok = scp_modify(ctx, OSDP_FLAG_ENFORCE_SECURE, true) == 0 &&
	     scp_modify(ctx, OSDP_FLAG_ENFORCE_SECURE, false) == -1 &&
	     is_enforce_secure(pd);
	osdp_cp_teardown(ctx);
	return ok;
}

static bool modify_flag_refuses_enforce_secure_without_a_key(void)
{
	osdp_t *ctx = scp_cp_setup(NULL, 0);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = scp_modify(ctx, OSDP_FLAG_ENFORCE_SECURE, true) == -1 &&
	     !is_enforce_secure(pd);
	osdp_cp_teardown(ctx);
	return ok;
}

/* A refused flag must not let its companions through. */
static bool modify_flag_rejection_is_all_or_nothing(void)
{
	const uint32_t mixed = OSDP_FLAG_ENFORCE_SECURE |
			       OSDP_FLAG_IGN_UNSOLICITED;
	osdp_t *ctx = scp_cp_setup(scp_scbk, OSDP_FLAG_ENFORCE_SECURE |
					     OSDP_FLAG_IGN_UNSOLICITED);
	struct osdp_pd *pd;
	bool ok;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	ok = scp_modify(ctx, mixed, false) == -1 &&
	     is_enforce_secure(pd) &&
	     ISSET_FLAG(pd, PD_FLAG_IGNORE_USR);
	osdp_cp_teardown(ctx);
	return ok;
}

/*
 * 0x63 sits inside the command ID range but has no assigned command. Before a
 * session is up, ENFORCE_SECURE must turn it away with a plain NAK, the same
 * as any other command outside the handshake allow-list.
 */
static bool enforce_secure_naks_unassigned_command(void)
{
	struct osdp *ctx = scp_pd_setup(scp_scbk, OSDP_FLAG_ENFORCE_SECURE);
	uint8_t pkt[SCP_BUF_MAX];
	struct osdp_pd *pd;
	bool ok;
	int len;

	if (!ctx) {
		return false;
	}
	pd = osdp_to_pd(ctx, 0);
	len = scp_build_cmd(0, NULL, 0, 0x63, NULL, 0, pkt);
	scp_exchange(ctx, pkt, len);
	ok = scp_reply_byte(pd, 0) == REPLY_NAK &&
	     scp_reply_byte(pd, 1) == OSDP_PD_NAK_SC_COND;
	osdp_pd_teardown((osdp_t *)ctx);
	return ok;
}

void run_sc_policy_tests(struct test *t)
{
	printf("\nStarting sc_policy tests\n");

#ifndef OPT_OSDP_LOG_MINIMAL
	osdp_logger_init("osdp::pd", t->loglevel, NULL);
#else
	ARG_UNUSED(t);
#endif

	TEST_CASE(t, "sc_active_rejects_command_under_scs11",
		  sc_active_rejects_command_under_scs11());
	TEST_CASE(t, "sc_active_allows_chlng_restart_under_scs11",
		  sc_active_allows_chlng_restart_under_scs11());
	TEST_CASE(t, "enforce_secure_naks_unassigned_command",
		  enforce_secure_naks_unassigned_command());
	TEST_CASE(t, "scbk_d_main_key_is_treated_as_absent",
		  scbk_d_main_key_is_treated_as_absent());
	TEST_CASE(t, "zero_main_key_is_treated_as_absent",
		  zero_main_key_is_treated_as_absent());
	TEST_CASE(t, "keyed_pd_is_not_in_install_mode",
		  keyed_pd_is_not_in_install_mode());
	TEST_CASE(t, "keyless_pd_pdcap_reports_no_comsec",
		  keyless_pd_pdcap_reports_no_comsec());
	TEST_CASE(t, "keyless_pd_naks_chlng", keyless_pd_naks_chlng());
	TEST_CASE(t, "install_mode_pd_answers_chlng",
		  install_mode_pd_answers_chlng());
	TEST_CASE(t, "install_mode_keyless_pd_answers_on_no_key",
		  install_mode_keyless_pd_answers_on_no_key());
	TEST_CASE(t, "install_mode_keyless_pd_refuses_zero_key_scrypt",
		  install_mode_keyless_pd_refuses_zero_key_scrypt());
	TEST_CASE(t, "install_mode_keyless_pd_refuses_any_scrypt",
		  install_mode_keyless_pd_refuses_any_scrypt());
	TEST_CASE(t, "install_mode_zero_key_pd_answers_on_no_key",
		  install_mode_zero_key_pd_answers_on_no_key());
	TEST_CASE(t, "install_mode_scbk_d_key_pd_answers_on_no_key",
		  install_mode_scbk_d_key_pd_answers_on_no_key());
	TEST_CASE(t, "install_mode_keyed_pd_answers_real_key_chlng",
		  install_mode_keyed_pd_answers_real_key_chlng());
	TEST_CASE(t, "scbkd_choice_does_not_outlive_its_chlng",
		  scbkd_choice_does_not_outlive_its_chlng());
	TEST_CASE(t, "scrypt_selector_does_not_switch_key",
		  scrypt_selector_does_not_switch_key());
	TEST_CASE(t, "refused_chlng_leaves_key_choice",
		  refused_chlng_leaves_key_choice());
	TEST_CASE(t, "scrypt_before_any_chlng_is_refused",
		  scrypt_before_any_chlng_is_refused());
	TEST_CASE(t, "scrypt_of_an_ended_session_is_refused",
		  scrypt_of_an_ended_session_is_refused());
	TEST_CASE(t, "scrypt_after_another_command_is_refused",
		  scrypt_after_another_command_is_refused());
	TEST_CASE(t, "chlng_is_good_for_one_scrypt",
		  chlng_is_good_for_one_scrypt());
	TEST_CASE(t, "damaged_scrypt_can_be_resent",
		  damaged_scrypt_can_be_resent());
	TEST_CASE(t, "ended_session_leaves_only_the_scbk",
		  ended_session_leaves_only_the_scbk());
	TEST_CASE(t, "seq0_plaintext_command_naked_after_session",
		  seq0_plaintext_command_naked_after_session());
	TEST_CASE(t, "seq0_plaintext_id_answered_after_session",
		  seq0_plaintext_id_answered_after_session());
	TEST_CASE(t, "scbkd_session_does_not_refuse_plaintext",
		  scbkd_session_does_not_refuse_plaintext());
	TEST_CASE(t, "set_capabilities_can_disable_sc",
		  set_capabilities_can_disable_sc());
	TEST_CASE(t, "set_capabilities_is_refused_after_refresh",
		  set_capabilities_is_refused_after_refresh());
	TEST_CASE(t, "setup_rejects_contradictory_security",
		  setup_rejects_contradictory_security());
	TEST_CASE(t, "only_install_mode_falls_back_to_scbkd",
		  only_install_mode_falls_back_to_scbkd());
	TEST_CASE(t, "established_pd_never_falls_back_to_scbkd",
		  established_pd_never_falls_back_to_scbkd());
	TEST_CASE(t, "enforce_secure_still_wins_over_the_latch",
		  enforce_secure_still_wins_over_the_latch());
	TEST_CASE(t, "modify_flag_refuses_install_mode",
		  modify_flag_refuses_install_mode());
	TEST_CASE(t, "modify_flag_refuses_clearing_enforce_secure",
		  modify_flag_refuses_clearing_enforce_secure());
	TEST_CASE(t, "modify_flag_refuses_enforce_secure_without_a_key",
		  modify_flag_refuses_enforce_secure_without_a_key());
	TEST_CASE(t, "modify_flag_rejection_is_all_or_nothing",
		  modify_flag_rejection_is_all_or_nothing());
}
