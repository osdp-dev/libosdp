/*
 * Copyright (c) 2026 Siddharth Chandrasekaran <sidcha@osdp.dev>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file What a CP makes of the replies it gets. The PD here is a script: each
 * case answers the CP's commands frame by frame, so a reply can be anything,
 * whether or not a LibOSDP PD would ever send it.
 */

#include <unistd.h>

#include "test.h"

extern uint16_t test_osdp_compute_crc16(const uint8_t *buf, size_t len);

#define CPR_ADDR 101
#define CPR_BAUD 9600
#define CPR_BUF_MAX 256

/* Longer than the CP's poll interval, shorter than its reply timeout. */
#define CPR_WAIT_MS 150

/* osdp_phy.c keeps PKT_CONTROL_* private */
#define CPR_CTRL_SQN 0x03
#define CPR_CTRL_CRC 0x04
#define CPR_CTRL_SCB 0x08

static const uint8_t cpr_scbk[16] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f
};

static struct {
	osdp_t *ctx;
	uint8_t rx[CPR_BUF_MAX];
	int rx_len;
	uint8_t tx[CPR_BUF_MAX];
	int tx_len;
	int card_reads;
	int completions;
	enum osdp_completion_status status; /* of the last completion */
	int send_error; /* what the next send returns, if not 0 */
} g_cpr;

static uint32_t g_cpr_baud_rate = CPR_BAUD;

static int cpr_send(void *data, uint8_t *buf, int len)
{
	ARG_UNUSED(data);
	if (g_cpr.send_error) {
		return g_cpr.send_error;
	}
	if (len > CPR_BUF_MAX) {
		return -1;
	}
	memcpy(g_cpr.tx, buf, len);
	g_cpr.tx_len = len;
	return len;
}

#ifndef OPT_OSDP_RX_ZERO_COPY
static int cpr_recv(void *data, uint8_t *buf, int max_len)
{
	int len = g_cpr.rx_len;

	ARG_UNUSED(data);
	if (len > max_len) {
		len = max_len;
	}
	memcpy(buf, g_cpr.rx, len);
	g_cpr.rx_len = 0;
	return len;
}
#else
static int cpr_recv_pkt(void *data, const uint8_t **buf, int *max_len)
{
	ARG_UNUSED(data);
	if (g_cpr.rx_len == 0) {
		return -1;
	}
	*buf = g_cpr.rx;
	*max_len = g_cpr.rx_len;
	return 0;
}

static void cpr_release_pkt(void *data, const uint8_t *buf)
{
	ARG_UNUSED(data);
	ARG_UNUSED(buf);
	g_cpr.rx_len = 0;
}
#endif /* OPT_OSDP_RX_ZERO_COPY */

static int cpr_event_cb(void *arg, int pd, struct osdp_event *ev)
{
	ARG_UNUSED(arg);
	ARG_UNUSED(pd);
	if (ev->type == OSDP_EVENT_CARDREAD) {
		g_cpr.card_reads++;
	}
	return 0;
}

static void cpr_completion_cb(void *arg, int pd, struct osdp_cmd *cmd,
			      enum osdp_completion_status status)
{
	ARG_UNUSED(arg);
	ARG_UNUSED(pd);
	ARG_UNUSED(cmd);
	g_cpr.completions++;
	g_cpr.status = status;
}

static struct osdp_pd *cpr_pd(void)
{
	return osdp_to_pd(g_cpr.ctx, 0);
}

static int cpr_tx_cmd_off(void)
{
	return osdp_phy_packet_get_data_offset(cpr_pd(), g_cpr.tx);
}

/* Refresh the CP until it sends a command; 0 if it stays quiet. */
static uint8_t cpr_next_command(void)
{
	int i;

	g_cpr.tx_len = 0;
	for (i = 0; i < CPR_WAIT_MS && g_cpr.tx_len == 0; i++) {
		osdp_cp_refresh(g_cpr.ctx);
		if (g_cpr.tx_len == 0) {
			usleep(1000);
		}
	}
	return g_cpr.tx_len ? g_cpr.tx[cpr_tx_cmd_off()] : 0;
}

/*
 * Answer the command the CP sent last, under its own sequence number, and
 * return the command that follows. `scs` is a handshake security block type,
 * or 0 for a plaintext reply.
 */
static uint8_t cpr_answer(uint8_t scs, uint8_t reply_id, const uint8_t *data,
			  int data_len)
{
	int mark = IS_ENABLED(OPT_OSDP_SKIP_MARK_BYTE) ? 0 : 1;
	int len = 0, pkt_len = 5 + (scs ? 3 : 0) + 1 + data_len + 2;
	uint8_t *out = g_cpr.rx;
	uint16_t crc16;

	if (mark) {
		out[len++] = 0xff;
	}
	out[len++] = 0x53;
	out[len++] = CPR_ADDR | 0x80;
	out[len++] = pkt_len & 0xff;
	out[len++] = pkt_len >> 8;
	out[len++] = (g_cpr.tx[mark + 4] & CPR_CTRL_SQN) | CPR_CTRL_CRC |
		     (scs ? CPR_CTRL_SCB : 0);
	if (scs) {
		out[len++] = 3;
		out[len++] = scs;
		out[len++] = 1;
	}
	out[len++] = reply_id;
	if (data_len) {
		memcpy(out + len, data, data_len);
		len += data_len;
	}
	crc16 = test_osdp_compute_crc16(out + mark, len - mark);
	out[len++] = crc16 & 0xff;
	out[len++] = crc16 >> 8;
	g_cpr.rx_len = len;
	return cpr_next_command();
}

static uint8_t cpr_answer_card_read(void)
{
	/* reader 0, raw format, 26 bits */
	const uint8_t raw[] = { 0, 0, 26, 0, 0xde, 0xad, 0xbe, 0x40 };

	return cpr_answer(0, REPLY_RAW, raw, sizeof(raw));
}

static uint8_t cpr_answer_com(uint8_t address, uint32_t baud_rate)
{
	uint8_t com[REPLY_COM_DATA_LEN] = { address };
	int pos = 1;

	bwrite_u32_le(baud_rate, com, &pos);
	return cpr_answer(0, REPLY_COM, com, sizeof(com));
}

/* Answer ID and CAP; returns the command the CP moves on to. */
static uint8_t cpr_identify(bool sc_capable)
{
	const uint8_t id[REPLY_PDID_DATA_LEN] = { 1, 2, 3, 4, 5, 6 };
	const uint8_t cap[] = {
		OSDP_PD_CAP_CHECK_CHARACTER_SUPPORT, 1, 0,
		OSDP_PD_CAP_COMMUNICATION_SECURITY, sc_capable, 0,
		OSDP_PD_CAP_READERS, 0, 1,
	};

	if (g_cpr.tx[cpr_tx_cmd_off()] != CMD_ID ||
	    cpr_answer(0, REPLY_PDID, id, sizeof(id)) != CMD_CAP) {
		return 0;
	}
	return cpr_answer(0, REPLY_PDCAP, cap, sizeof(cap));
}

/* Too long for one chunk, so that an accepted FTSTAT asks for the next. */
#define CPR_FILE_SIZE 2000

static int cpr_file_open(void *arg, int file_id, uint32_t *size)
{
	ARG_UNUSED(arg);
	ARG_UNUSED(file_id);
	*size = CPR_FILE_SIZE;
	return 0;
}

static int cpr_file_read(void *arg, void *buf, uint32_t size, uint32_t offset)
{
	ARG_UNUSED(arg);
	ARG_UNUSED(offset);
	memset(buf, 0xa5, size);
	return size;
}

static int cpr_file_write(void *arg, const void *buf, uint32_t size,
			  uint32_t offset)
{
	ARG_UNUSED(arg);
	ARG_UNUSED(buf);
	ARG_UNUSED(offset);
	return size;
}

static int cpr_file_close(void *arg)
{
	ARG_UNUSED(arg);
	return 0;
}

static const struct osdp_file_ops cpr_file_ops = {
	.open = cpr_file_open,
	.read = cpr_file_read,
	.write = cpr_file_write,
	.close = cpr_file_close,
};

/* Set up a CP and leave it with its first command, an ID, on the wire. */
static bool cpr_begin(const uint8_t *scbk, uint32_t flags)
{
	struct osdp_channel chn = {
		.send = cpr_send,
#ifndef OPT_OSDP_RX_ZERO_COPY
		.recv = cpr_recv,
#else
		.recv_pkt = cpr_recv_pkt,
		.release_pkt = cpr_release_pkt,
#endif
	};
	osdp_pd_info_t info = {
		.address = CPR_ADDR,
		.baud_rate = g_cpr_baud_rate,
		.flags = flags,
		.scbk = scbk,
	};

	memset(&g_cpr, 0, sizeof(g_cpr));
	g_cpr.ctx = osdp_cp_setup(&chn, 1, &info);
	if (!g_cpr.ctx ||
	    osdp_file_register_ops(g_cpr.ctx, 0, &cpr_file_ops)) {
		return false;
	}
	osdp_cp_set_event_callback(g_cpr.ctx, cpr_event_cb, NULL);
	osdp_cp_set_command_completion_callback(g_cpr.ctx, cpr_completion_cb,
						NULL);
	return cpr_next_command() == CMD_ID;
}

static bool cpr_end(bool ok)
{
	if (g_cpr.ctx) {
		osdp_cp_teardown(g_cpr.ctx);
		g_cpr.ctx = NULL;
	}
	return ok;
}

/* Bring a plaintext PD online, up to its first POLL. */
static bool cpr_begin_online(uint32_t flags)
{
	return cpr_begin(NULL, flags) &&
	       cpr_identify(false) == CMD_ACURXSIZE &&
	       cpr_answer(0, REPLY_ACK, NULL, 0) == CMD_POLL;
}

/* --- cases --- */

static bool card_read_answering_a_poll_is_reported(void)
{
	bool ok = cpr_begin_online(0);

	ok = ok && cpr_answer_card_read() == CMD_POLL && g_cpr.card_reads == 1;
	return cpr_end(ok);
}

/* A reply that does not answer the command must have no effect at all: going
 * offline over it afterwards is too late once the app has seen the event. */
static bool card_read_answering_a_chlng_is_dropped(uint32_t flags)
{
	bool ok = cpr_begin(cpr_scbk, flags) &&
		  cpr_identify(true) == CMD_CHLNG;

	cpr_answer_card_read();
	return cpr_end(ok && g_cpr.card_reads == 0);
}

static bool card_read_answering_an_id_is_dropped(void)
{
	bool ok = cpr_begin(NULL, 0);

	cpr_answer_card_read();
	return cpr_end(ok && g_cpr.card_reads == 0);
}

static bool cpr_link_params_unchanged(void)
{
	return cpr_pd()->address == CPR_ADDR && cpr_pd()->baud_rate == CPR_BAUD;
}

static bool com_answering_a_chlng_is_dropped(void)
{
	bool ok = cpr_begin(cpr_scbk, 0) && cpr_identify(true) == CMD_CHLNG;

	cpr_answer_com(1, 0);
	return cpr_end(ok && cpr_link_params_unchanged());
}

/*
 * OSDP_FLAG_IGN_UNSOLICITED keeps the PD online through a reply the CP did
 * not ask for. Ignoring it means not acting on it, and moving on: a POLL
 * repeated under the same sequence number would only fetch it again.
 */
static bool unsolicited_poll_reply_is_ignored(uint8_t reply_id)
{
	const uint8_t com[REPLY_COM_DATA_LEN] = { 1, 0, 0, 0, 0 };
	int mark = IS_ENABLED(OPT_OSDP_SKIP_MARK_BYTE) ? 0 : 1;
	bool ok = cpr_begin_online(OSDP_FLAG_IGN_UNSOLICITED);
	uint8_t seq = g_cpr.tx[mark + 4] & CPR_CTRL_SQN;

	ok = ok && cpr_answer(0, reply_id, com, sizeof(com)) == CMD_POLL &&
	     (g_cpr.tx[mark + 4] & CPR_CTRL_SQN) == seq % 3 + 1 &&
	     cpr_link_params_unchanged();
	return cpr_end(ok);
}

/* Send a COMSET and answer it with the given values; returns the CP's next
 * command, 0 if it took the PD offline. */
static uint8_t cpr_comset(struct osdp_cmd *cmd, uint8_t address,
			  uint32_t baud_rate)
{
	*cmd = (struct osdp_cmd){
		.id = OSDP_CMD_COMSET,
		.comset = { .address = 5, .baud_rate = 115200 },
	};
	if (!cpr_begin_online(0) ||
	    osdp_cp_submit_command(g_cpr.ctx, 0, cmd) ||
	    cpr_answer(0, REPLY_ACK, NULL, 0) != CMD_COMSET) {
		return 0;
	}
	return cpr_answer_com(address, baud_rate);
}

static bool com_answering_a_comset_is_applied(void)
{
	struct osdp_cmd cmd;

	cpr_comset(&cmd, 5, 115200);
	return cpr_end(cpr_pd()->address == 5 && cpr_pd()->baud_rate == 115200);
}

/* The PD names the values it will use, which need not be the ones asked for
 * (v2.2 section 6.13), but they do have to be ones OSDP allows. */
static bool com_with_unusable_values_is_dropped(void)
{
	static const struct {
		uint8_t address;
		uint32_t baud_rate;
	} bad[] = {
		{ 5, 0 }, { 5, 1 }, { 0x7F, 115200 }, { 0x85, 115200 },
	};
	struct osdp_cmd cmd;
	size_t i;
	bool ok = true;

	for (i = 0; i < ARRAY_SIZEOF(bad); i++) {
		cpr_comset(&cmd, bad[i].address, bad[i].baud_rate);
		if (!cpr_link_params_unchanged()) {
			printf(SUB_2 "took address %d baud %u\n",
			       bad[i].address, (unsigned)bad[i].baud_rate);
			ok = false;
		}
		cpr_end(true);
	}
	return ok;
}

/* The baud rate only stretches the reply timeout; an app that leaves it
 * unset still gets a working link. */
static bool unset_baud_rate_still_polls(void)
{
	bool ok;

	g_cpr_baud_rate = 0;
	ok = cpr_begin_online(0);
	g_cpr_baud_rate = CPR_BAUD;
	return cpr_end(ok);
}

/* Answer the first chunk of a file with an FTSTAT of the given length;
 * returns the CP's next command, 0 if it took the PD offline. */
static uint8_t cpr_file_tx_answer_ftstat(int len)
{
	const uint8_t ftstat[8] = { 0 }; /* proceed, without interleaving */
	struct osdp_cmd cmd = {
		.id = OSDP_CMD_FILE_TX,
		.file_tx = { .id = 1 },
	};
	uint8_t next = CMD_POLL;
	bool ok;
	int i;

	ok = cpr_begin_online(0) &&
	     osdp_cp_submit_command(g_cpr.ctx, 0, &cmd) == 0;
	for (i = 0; ok && i < 5 && next == CMD_POLL; i++) {
		next = cpr_answer(0, REPLY_ACK, NULL, 0);
	}
	if (next == CMD_FILETRANSFER) {
		next = cpr_answer(0, REPLY_FTSTAT, ftstat, len);
	} else {
		printf(SUB_2 "file transfer did not start\n");
		next = 0xff;
	}
	cpr_end(true);
	return next;
}

static bool ftstat_of_wrong_length_is_dropped(void)
{
	return cpr_file_tx_answer_ftstat(7) == CMD_FILETRANSFER &&
	       cpr_file_tx_answer_ftstat(6) == 0 &&
	       cpr_file_tx_answer_ftstat(8) == 0;
}

/* The reply to the command before says nothing about one that never went out:
 * it failed, though with nothing wrong on the link. */
static bool command_that_cannot_be_built_fails(void)
{
	struct osdp_cmd cmd = {
		.id = OSDP_CMD_BIOMATCH,
		.biomatch = { .length = OSDP_CMD_BIOMATCH_MAX_TEMPLATE_LEN },
	};
	bool ok = cpr_begin_online(0) &&
		  osdp_cp_submit_command(g_cpr.ctx, 0, &cmd) == 0;

	/* The least a PD may have, which such a template does not fit */
	cpr_pd()->peer_rx_size = 128;
	ok = ok && cpr_answer(0, REPLY_ACK, NULL, 0) == CMD_POLL &&
	     g_cpr.completions == 1 &&
	     g_cpr.status == OSDP_COMPLETION_FAILED;
	return cpr_end(ok);
}

static bool command_the_channel_refuses_fails(void)
{
	struct osdp_cmd cmd = {
		.id = OSDP_CMD_BUZZER,
		.buzzer = { .control_code = 1, .on_count = 1, .rep_count = 1 },
	};
	bool ok = cpr_begin_online(0) &&
		  osdp_cp_submit_command(g_cpr.ctx, 0, &cmd) == 0;

	g_cpr.send_error = -1;
	ok = ok && cpr_answer(0, REPLY_ACK, NULL, 0) == 0 &&
	     g_cpr.completions == 1 &&
	     g_cpr.status == OSDP_COMPLETION_FAILED &&
	     cpr_pd()->state == OSDP_CP_STATE_OFFLINE;
	return cpr_end(ok);
}

/* Answer the CP's CHLNG and SCRYPT as a PD holding `scbk` (NULL for SCBK-D)
 * would. `pd` keeps the PD's side of the handshake. */
static uint8_t cpr_answer_chlng(struct osdp_pd *pd, const uint8_t *scbk)
{
	uint8_t ccrypt[REPLY_CCRYPT_DATA_LEN];

	memset(pd, 0, sizeof(*pd));
	SET_FLAG(pd, PD_FLAG_PD_MODE);
	if (scbk) {
		memcpy(pd->sc.scbk, scbk, 16);
	} else {
		SET_FLAG(pd, PD_FLAG_SC_USE_SCBKD);
	}
	memcpy(pd->sc.cp_random, g_cpr.tx + cpr_tx_cmd_off() + 1, 8);
	memset(pd->sc.pd_random, 0x5a, 8);
	osdp_compute_session_keys(pd);
	osdp_compute_pd_cryptogram(pd);
	memcpy(ccrypt, pd->sc.pd_client_uid, 8);
	memcpy(ccrypt + 8, pd->sc.pd_random, 8);
	memcpy(ccrypt + 16, pd->sc.pd_cryptogram, 16);
	return cpr_answer(SCS_12, REPLY_CCRYPT, ccrypt, sizeof(ccrypt));
}

static uint8_t cpr_answer_scrypt(struct osdp_pd *pd)
{
	memcpy(pd->sc.cp_cryptogram, g_cpr.tx + cpr_tx_cmd_off() + 1, 16);
	osdp_compute_rmac_i(pd);
	return cpr_answer(SCS_14, REPLY_RMAC_I, pd->sc.r_mac, 16);
}

/* The key selector of the CHLNG on the wire: 0 for SCBK-D, 1 for the SCBK. */
static uint8_t cpr_chlng_key(void)
{
	return g_cpr.tx[cpr_tx_cmd_off() - 1];
}

/* SCBK-D is for install mode only (v2.2 section D.8). */
static bool scbkd_is_not_tried_outside_install_mode(void)
{
	struct osdp_pd pd;
	bool ok;

	ok = cpr_begin(cpr_scbk, 0) && cpr_identify(true) == CMD_CHLNG &&
	     cpr_chlng_key() == 1 &&
	     cpr_answer_chlng(&pd, NULL) == CMD_ACURXSIZE &&
	     !sc_is_active(cpr_pd());
	return cpr_end(ok);
}

static bool scbkd_is_tried_in_install_mode(void)
{
	struct osdp_pd pd;
	bool ok;

	ok = cpr_begin(cpr_scbk, OSDP_FLAG_INSTALL_MODE) &&
	     cpr_identify(true) == CMD_CHLNG && cpr_chlng_key() == 1 &&
	     cpr_answer_chlng(&pd, NULL) == CMD_CHLNG && cpr_chlng_key() == 0 &&
	     cpr_answer_chlng(&pd, NULL) == CMD_SCRYPT &&
	     cpr_answer_scrypt(&pd) == CMD_KEYSET;
	return cpr_end(ok);
}

/* Bring a PD online in a secure channel on the SCBK, up to the first command
 * of the session. */
static bool cpr_begin_secure(void)
{
	struct osdp_pd pd;

	return cpr_begin(cpr_scbk, 0) && cpr_identify(true) == CMD_CHLNG &&
	       cpr_answer_chlng(&pd, cpr_scbk) == CMD_SCRYPT &&
	       cpr_answer_scrypt(&pd) == CMD_ACURXSIZE &&
	       sc_is_active(cpr_pd());
}

static uint8_t cpr_answer_nak(void)
{
	const uint8_t code = OSDP_PD_NAK_SC_UNSUP;

	return cpr_answer(0, REPLY_NAK, &code, 1);
}

/* v2.2 section D.1.3 has the ACU redo a handshake that fails. A PD that never
 * had a session may do without one; one that did has no reason to. */
static bool secured_pd_failing_chlng_goes_offline(void)
{
	bool ok = cpr_begin_secure();

	/* An unMAC'd reply ends the session */
	ok = ok && cpr_answer(0, REPLY_ACK, NULL, 0) == CMD_CHLNG &&
	     cpr_answer_nak() == 0;
	return cpr_end(ok);
}

static bool secured_pd_failing_scrypt_goes_offline(void)
{
	struct osdp_pd pd;
	bool ok = cpr_begin_secure();

	ok = ok && cpr_answer(0, REPLY_ACK, NULL, 0) == CMD_CHLNG &&
	     cpr_answer_chlng(&pd, cpr_scbk) == CMD_SCRYPT &&
	     cpr_answer_nak() == 0;
	return cpr_end(ok);
}

static bool secured_pd_dropping_the_capability_goes_offline(void)
{
	bool ok = cpr_begin_secure();

	/* Disabling waits for the command on the wire to be answered */
	ok = ok && osdp_cp_disable_pd(g_cpr.ctx, 0) == 0 &&
	     cpr_answer(0, REPLY_ACK, NULL, 0) == 0 &&
	     osdp_cp_enable_pd(g_cpr.ctx, 0) == 0 &&
	     cpr_next_command() == CMD_ID && cpr_identify(false) == 0;
	return cpr_end(ok);
}

static bool unsecured_pd_failing_chlng_stays_online(void)
{
	bool ok = cpr_begin(cpr_scbk, 0) && cpr_identify(true) == CMD_CHLNG &&
		  cpr_answer_nak() == CMD_ACURXSIZE;

	return cpr_end(ok);
}

/* However the session was lost, nothing but a handshake may follow it. */
static bool secured_pd_without_a_session_is_challenged(void)
{
	bool ok = cpr_begin_secure();

	if (ok) {
		osdp_phy_state_reset(cpr_pd(), false);
		sc_deactivate(cpr_pd());
		/* Not due for the periodic retry */
		cpr_pd()->sc_tstamp = osdp_millis_now();
	}
	return cpr_end(ok && cpr_next_command() == CMD_CHLNG);
}

/* Nor may the command on the wire be repeated outside the session it was
 * first sent in. */
static bool command_is_not_retried_without_its_session(void)
{
	bool ok = cpr_begin_secure();
	uint8_t next = 0;
	int i;

	if (ok) {
		sc_deactivate(cpr_pd());
		cpr_pd()->sc_tstamp = osdp_millis_now();
	}
	/* The reply has to time out first */
	for (i = 0; ok && i < 10 && next == 0; i++) {
		next = cpr_next_command();
	}
	return cpr_end(ok && next == CMD_CHLNG);
}

/* A command queued meanwhile waits for the session, and goes out in it. */
static bool enforce_secure_raised_online_starts_a_session(void)
{
	struct osdp_cmd cmd = {
		.id = OSDP_CMD_BUZZER,
		.buzzer = { .control_code = 1, .on_count = 1, .rep_count = 1 },
	};
	struct osdp_pd pd;
	bool ok = cpr_begin(cpr_scbk, 0) && cpr_identify(true) == CMD_CHLNG &&
		  cpr_answer_nak() == CMD_ACURXSIZE &&
		  osdp_cp_modify_flag(g_cpr.ctx, 0, OSDP_FLAG_ENFORCE_SECURE,
				      true) == 0 &&
		  osdp_cp_submit_command(g_cpr.ctx, 0, &cmd) == 0;

	ok = ok && cpr_answer(0, REPLY_ACK, NULL, 0) == CMD_CHLNG &&
	     g_cpr.completions == 0 &&
	     cpr_answer_chlng(&pd, cpr_scbk) == CMD_SCRYPT &&
	     cpr_answer_scrypt(&pd) == CMD_BUZ && sc_is_active(cpr_pd());
	return cpr_end(ok);
}

void run_cp_reply_tests(struct test *t)
{
	printf("\nStarting CP reply tests\n");

#ifndef OPT_OSDP_LOG_MINIMAL
	osdp_logger_init("osdp::cp", t->loglevel, NULL);
#endif

	TEST_CASE(t, "card_read_answering_a_poll_is_reported",
		  card_read_answering_a_poll_is_reported());
	TEST_CASE(t, "card_read_answering_a_chlng_is_dropped",
		  card_read_answering_a_chlng_is_dropped(0));
	TEST_CASE(t, "card_read_answering_a_chlng_is_dropped_enforcing",
		  card_read_answering_a_chlng_is_dropped(
			  OSDP_FLAG_ENFORCE_SECURE));
	TEST_CASE(t, "card_read_answering_an_id_is_dropped",
		  card_read_answering_an_id_is_dropped());
	TEST_CASE(t, "com_answering_a_chlng_is_dropped",
		  com_answering_a_chlng_is_dropped());
	TEST_CASE(t, "com_answering_a_comset_is_applied",
		  com_answering_a_comset_is_applied());
	TEST_CASE(t, "com_with_unusable_values_is_dropped",
		  com_with_unusable_values_is_dropped());
	TEST_CASE(t, "unset_baud_rate_still_polls",
		  unset_baud_rate_still_polls());
	TEST_CASE(t, "unsolicited_com_is_ignored",
		  unsolicited_poll_reply_is_ignored(REPLY_COM));
	TEST_CASE(t, "unsolicited_unknown_reply_is_ignored",
		  unsolicited_poll_reply_is_ignored(0xAF));
	TEST_CASE(t, "ftstat_of_wrong_length_is_dropped",
		  ftstat_of_wrong_length_is_dropped());
	TEST_CASE(t, "command_that_cannot_be_built_fails",
		  command_that_cannot_be_built_fails());
	TEST_CASE(t, "command_the_channel_refuses_fails",
		  command_the_channel_refuses_fails());
	TEST_CASE(t, "scbkd_is_not_tried_outside_install_mode",
		  scbkd_is_not_tried_outside_install_mode());
	TEST_CASE(t, "scbkd_is_tried_in_install_mode",
		  scbkd_is_tried_in_install_mode());
	TEST_CASE(t, "secured_pd_failing_chlng_goes_offline",
		  secured_pd_failing_chlng_goes_offline());
	TEST_CASE(t, "secured_pd_failing_scrypt_goes_offline",
		  secured_pd_failing_scrypt_goes_offline());
	TEST_CASE(t, "secured_pd_dropping_the_capability_goes_offline",
		  secured_pd_dropping_the_capability_goes_offline());
	TEST_CASE(t, "unsecured_pd_failing_chlng_stays_online",
		  unsecured_pd_failing_chlng_stays_online());
	TEST_CASE(t, "secured_pd_without_a_session_is_challenged",
		  secured_pd_without_a_session_is_challenged());
	TEST_CASE(t, "command_is_not_retried_without_its_session",
		  command_is_not_retried_without_its_session());
	TEST_CASE(t, "enforce_secure_raised_online_starts_a_session",
		  enforce_secure_raised_online_starts_a_session());
}
