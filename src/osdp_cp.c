/*
 * Copyright (c) 2019-2026 Siddharth Chandrasekaran <sidcha@osdp.dev>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>

#include "osdp_common.h"
#include "osdp_file.h"
#include "osdp_piv.h"
#include "osdp_bio.h"
#include "osdp_diag.h"
#include "osdp_metrics.h"
#include "osdp_trs.h"

enum osdp_cp_error_e {
	OSDP_CP_ERR_NONE = 0,
	OSDP_CP_ERR_GENERIC = -1,
	OSDP_CP_ERR_NO_DATA = -2,
	OSDP_CP_ERR_RETRY_CMD = -3,
	OSDP_CP_ERR_DEFER = -4,
	OSDP_CP_ERR_INPROG = -5,
	OSDP_CP_ERR_UNKNOWN = -6,
	OSDP_CP_ERR_SEQ_NUM = -7,
	OSDP_CP_ERR_APP = -8, /* Application layer error */
};

static void notify_pd_id(struct osdp_pd *pd);
static void notify_sc_status(struct osdp_pd *pd);
static int cp_drain_queue(struct osdp_pd *pd,
			  enum osdp_completion_status status);

static void cp_dispatch_event(struct osdp_pd *pd,
			      const struct osdp_event *event)
{
	struct osdp *ctx = pd_to_osdp(pd);

	if (ctx->event_callback) {
		ctx->event_callback(ctx->event_callback_arg, pd->idx,
				    (struct osdp_event *)event);
		osdp_metrics_report(pd, OSDP_METRIC_EVENT);
	}
}

static int cp_cmd_queue_init(struct osdp_pd *pd)
{
	queue_init(&pd->cmd_queue);
	return 0;
}

static inline void cp_cmd_free(struct osdp_pd *pd, const struct osdp_cmd *cmd)
{
	ARG_UNUSED(pd);
	ARG_UNUSED(cmd);
}

static int cp_cmd_enqueue(struct osdp_pd *pd, const struct osdp_cmd *cmd)
{
	queue_enqueue(&pd->cmd_queue, (queue_node_t *)&cmd->_node);
	return 0;
}

static int cp_cmd_dequeue(struct osdp_pd *pd, const struct osdp_cmd **cmd)
{
	queue_node_t *node;

	if (queue_dequeue(&pd->cmd_queue, &node))
		return -1;
	*cmd = CONTAINER_OF(node, struct osdp_cmd, _node);
	return 0;
}

/* TRS session markers are consumed by the library; they never go on the wire */
static bool cp_cmd_is_trs(const struct osdp_cmd *cmd, enum osdp_trs_cmd_e which)
{
	return cmd->id == OSDP_CMD_XWR && cmd->trs.command == which;
}

static inline void cp_complete_cmd(struct osdp_pd *pd,
				   const struct osdp_cmd *cmd,
				   enum osdp_completion_status status)
{
	struct osdp *ctx = pd_to_osdp(pd);

	/*
	 * An app KEYSET that went out is held until a session settles the key
	 * it staged; only then does the app learn whether that key is in use.
	 * A failed one is held too: a NAK, a timeout and BUSY exhaustion all
	 * look the same from here, and none shows the PD did not stage the
	 * key. It also starts a new session now rather than whenever this one
	 * ends, requested ahead of state_update()'s state checks so that it
	 * pre-empts the offline dwell a hard failure would pick. One flushed
	 * from the queue never reached the PD, so its key goes with it.
	 */
	if (cmd && cmd->id == OSDP_CMD_KEYSET &&
	    ISSET_FLAG(pd, PD_FLAG_KEYSET_PENDING)) {
		CLEAR_FLAG(pd, PD_FLAG_KEYSET_PENDING);
		if (status == OSDP_COMPLETION_OK ||
		    status == OSDP_COMPLETION_FAILED) {
			if (status != OSDP_COMPLETION_OK) {
				make_request(pd, CP_REQ_RESTART_SC);
			}
			pd->keyset_cmd = cmd;
			return;
		}
		if (status == OSDP_COMPLETION_FLUSHED) {
			osdp_drop_staged_scbk(pd);
		}
	}
	if (!cmd || !ctx->command_completion_callback)
		return;
	/* Ownership of the command returns to the application here, so it is
	 * handed back mutable; the const above is the promise we made while
	 * we held it. */
	ctx->command_completion_callback(ctx->command_completion_callback_arg,
					 pd->idx, (struct osdp_cmd *)cmd,
					 status);
}

void cp_complete_engine_cmd(struct osdp_pd *pd, const struct osdp_cmd *cmd,
			    enum osdp_completion_status status)
{
	cp_complete_cmd(pd, cmd, status);
	cp_cmd_free(pd, cmd);
}

/* Complete the card command whose answer the band was holding for, if any */
static void cp_trs_settle_answer(struct osdp_pd *pd,
				 enum osdp_completion_status status)
{
	const struct osdp_cmd *cmd = pd->trs.answer_cmd;

	if (cmd == NULL) {
		return;
	}
	pd->trs.answer_cmd = NULL;
	cp_complete_cmd(pd, cmd, status);
	cp_cmd_free(pd, cmd);
}

/* Complete the START or STOP waiting on the session's mode change, if any */
static void cp_trs_settle_session(struct osdp_pd *pd,
				  enum osdp_completion_status status)
{
	const struct osdp_cmd *cmd = pd->trs.session_cmd;

	if (cmd == NULL) {
		return;
	}
	pd->trs.session_cmd = NULL;
	cp_complete_cmd(pd, cmd, status);
	cp_cmd_free(pd, cmd);
}

/* Whether @reply answers card command @cmd */
static bool cp_trs_reply_answers(const struct osdp_cmd *cmd,
				 enum osdp_trs_reply_e reply)
{
	if (cmd == NULL) {
		return false;
	}
	switch (reply) {
	case OSDP_TRS_REPLY_ERROR:
		return true;
	case OSDP_TRS_REPLY_CARD_DATA:
		return cmd->trs.command == OSDP_TRS_CMD_SEND_APDU;
	case OSDP_TRS_REPLY_PIN_COMPLETE:
		return cmd->trs.command == OSDP_TRS_CMD_ENTER_PIN;
	case OSDP_TRS_REPLY_CARD_PRESENT:
		return cmd->trs.command == OSDP_TRS_CMD_CARD_SCAN;
	default:
		return false;
	}
}

/* Which multipart family an engine-owned command's operation belongs to; the
 * tag the completion hook matches p->msg_type against. */
static enum osdp_mp_msg_type cp_cmd_mp_type(int cmd_id)
{
	switch (cmd_id) {
	case OSDP_CMD_PIVDATA:
		return OSDP_MP_MSG_PIV;
	case OSDP_CMD_GENAUTH:
		return OSDP_MP_MSG_GENAUTH;
	case OSDP_CMD_CRAUTH:
		return OSDP_MP_MSG_CRAUTH;
	default:
		/* A command routed to an engine but missing from this map would
		 * be tagged with another family's type, and a mis-tagged slot
		 * never completes. Fail loudly instead. */
		BUG();
	}

	return OSDP_MP_MSG_PIV;
}

static inline void cp_own_engine_cmd(struct osdp_pd *pd,
				     const struct osdp_cmd *cmd,
				     enum osdp_mp_msg_type mp_type)
{
	pd->engine_cmd = cmd;
	pd->engine_cmd_mp_type = mp_type;
}

static const char *cp_get_cap_name(int cap)
{
	if (cap <= OSDP_PD_CAP_UNUSED || cap >= OSDP_PD_CAP_SENTINEL) {
		return "UNKNOWN";
	}
	const char *cap_name[] = {
		[OSDP_PD_CAP_CONTACT_STATUS_MONITORING] = "ContactStatusMonitoring",
		[OSDP_PD_CAP_OUTPUT_CONTROL] = "OutputControl",
		[OSDP_PD_CAP_CARD_DATA_FORMAT] = "CardDataFormat",
		[OSDP_PD_CAP_READER_LED_CONTROL] = "LEDControl",
		[OSDP_PD_CAP_READER_AUDIBLE_OUTPUT] = "AudibleControl",
		[OSDP_PD_CAP_READER_TEXT_OUTPUT] = "TextOutput",
		[OSDP_PD_CAP_TIME_KEEPING] = "TimeKeeping",
		[OSDP_PD_CAP_CHECK_CHARACTER_SUPPORT] = "CheckCharacter",
		[OSDP_PD_CAP_COMMUNICATION_SECURITY] = "CommunicationSecurity",
		[OSDP_PD_CAP_RECEIVE_BUFFERSIZE] = "ReceiveBufferSize",
		[OSDP_PD_CAP_LARGEST_COMBINED_MESSAGE_SIZE] = "CombinedMessageSize",
		[OSDP_PD_CAP_SMART_CARD_SUPPORT] = "SmartCard",
		[OSDP_PD_CAP_READERS] = "Reader",
		[OSDP_PD_CAP_BIOMETRICS] = "Biometric",
		[OSDP_PD_CAP_SECURE_PIN_ENTRY] = "SecurePinEntry",
		[OSDP_PD_CAP_OSDP_VERSION] = "OsdpVersion",
	};
	return cap_name[cap];
}

static void fill_local_keyset_cmd(struct osdp_pd *pd, struct osdp_cmd *cmd);

/**
 * Commands whose data block is filled in from an osdp_cmd that the app
 * queued. The rest are either self-contained or built from PD state.
 */
static bool cmd_needs_payload(int cmd_id)
{
	switch (cmd_id) {
	case CMD_OUT:
	case CMD_LED:
	case CMD_BUZ:
	case CMD_TEXT:
	case CMD_TDSET:
	case CMD_COMSET:
	case CMD_MFG:
	case CMD_BIOREAD:
	case CMD_BIOMATCH:
	case CMD_KEYSET:
		return true;
	default:
		return false;
	}
}

/**
 * Build the command in pd->cmd_id into buf. The command ID byte is written
 * here, ahead of the switch, so each case deals only with its data block and
 * max_len is the space that remains for it.
 *
 * Returns:
 * +ve: length of the command (ID byte inclusive)
 * -ve: error
 */
static int cp_build_command(struct osdp_pd *pd, const struct osdp_cmd *cmd,
			    uint8_t *buf, int max_len)
{
	int ret, len = 0;
	int data_off = osdp_phy_packet_get_data_offset(pd, buf);
	uint8_t *smb = osdp_phy_packet_get_smb(pd, buf);

	buf += data_off;
	max_len -= data_off;
	if (max_len <= 0) {
		return OSDP_CP_ERR_GENERIC;
	}

	if (!cmd && cmd_needs_payload(pd->cmd_id)) {
		LOG_ERR("No command payload to build CMD: %s(%02x)",
			osdp_cmd_name(pd->cmd_id), pd->cmd_id);
		return OSDP_CP_ERR_GENERIC;
	}

	/* A session can end in the middle of any state; whichever it was, only
	 * a new handshake may follow. */
	if (sc_is_missing(pd) && !cmd_is_allowed_without_sc(pd->cmd_id)) {
		LOG_WRN("CMD: %s(%02x) needs a secure channel; restarting it",
			osdp_cmd_name(pd->cmd_id), pd->cmd_id);
		make_request(pd, CP_REQ_RESTART_SC);
		return OSDP_CP_ERR_GENERIC;
	}

	if (!osdp_sc_accept_command(pd, pd->cmd_id)) {
		LOG_ERR("CMD: %s(%02x) is out of order in the SC handshake",
			osdp_cmd_name(pd->cmd_id), pd->cmd_id);
		return OSDP_CP_ERR_GENERIC;
	}

	buf[len++] = pd->cmd_id;
	max_len -= 1;

	switch (pd->cmd_id) {
	case CMD_POLL:
	case CMD_LSTAT:
	case CMD_ISTAT:
	case CMD_OSTAT:
	case CMD_RSTAT:
	case CMD_ABORT:
		/* These commands are just the ID byte; they carry no data */
		break;
	case CMD_ID:
		if (max_len < CMD_ID_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = 0x00;
		break;
	case CMD_CAP:
		if (max_len < CMD_CAP_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = 0x00;
		break;
	case CMD_OUT:
		if (max_len < CMD_OUT_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = cmd->output.output_no;
		buf[len++] = cmd->output.control_code;
		bwrite_u16_le(cmd->output.timer_count, buf, &len);
		break;
	case CMD_LED:
		if (max_len < CMD_LED_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = cmd->led.reader;
		buf[len++] = cmd->led.led_number;

		buf[len++] = cmd->led.temporary.control_code;
		buf[len++] = cmd->led.temporary.on_count;
		buf[len++] = cmd->led.temporary.off_count;
		buf[len++] = cmd->led.temporary.on_color;
		buf[len++] = cmd->led.temporary.off_color;
		bwrite_u16_le(cmd->led.temporary.timer_count, buf, &len);

		buf[len++] = cmd->led.permanent.control_code;
		buf[len++] = cmd->led.permanent.on_count;
		buf[len++] = cmd->led.permanent.off_count;
		buf[len++] = cmd->led.permanent.on_color;
		buf[len++] = cmd->led.permanent.off_color;
		break;
	case CMD_BUZ:
		if (max_len < CMD_BUZ_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = cmd->buzzer.reader;
		buf[len++] = cmd->buzzer.control_code;
		buf[len++] = cmd->buzzer.on_count;
		buf[len++] = cmd->buzzer.off_count;
		buf[len++] = cmd->buzzer.rep_count;
		break;
	case CMD_TEXT:
		if (cmd->text.length > OSDP_CMD_TEXT_MAX_LEN) {
			LOG_ERR("Invalid TEXT length (%d)", cmd->text.length);
			return OSDP_CP_ERR_GENERIC;
		}
		if (max_len < CMD_TEXT_DATA_LEN + cmd->text.length) {
			goto out_of_space;
		}
		buf[len++] = cmd->text.reader;
		buf[len++] = cmd->text.control_code;
		buf[len++] = cmd->text.temp_time;
		buf[len++] = cmd->text.offset_row;
		buf[len++] = cmd->text.offset_col;
		buf[len++] = cmd->text.length;
		memcpy(buf + len, cmd->text.data, cmd->text.length);
		len += cmd->text.length;
		break;
	case CMD_TDSET:
		if (max_len < CMD_TDSET_DATA_LEN) {
			goto out_of_space;
		}
		bwrite_u16_le(cmd->tdset.year, buf, &len);
		buf[len++] = cmd->tdset.month;
		buf[len++] = cmd->tdset.day;
		buf[len++] = cmd->tdset.hour;
		buf[len++] = cmd->tdset.minute;
		buf[len++] = cmd->tdset.second;
		break;
	case CMD_COMSET:
		if (max_len < CMD_COMSET_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = cmd->comset.address;
		bwrite_u32_le(cmd->comset.baud_rate, buf, &len);
		break;
	case CMD_MFG:
		if (cmd->mfg.length > OSDP_CMD_MFG_MAX_DATALEN) {
			LOG_ERR("Invalid MFG data length (%d)",
				cmd->mfg.length);
			return OSDP_CP_ERR_GENERIC;
		}
		if (max_len < CMD_MFG_DATA_LEN + cmd->mfg.length) {
			goto out_of_space;
		}
		bwrite_u24_le(cmd->mfg.vendor_code, buf, &len);
		memcpy(buf + len, cmd->mfg.data, cmd->mfg.length);
		len += cmd->mfg.length;
		break;
	case CMD_BIOREAD:
		if (max_len < CMD_BIOREAD_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = cmd->bioread.reader;
		buf[len++] = cmd->bioread.type;
		buf[len++] = cmd->bioread.format;
		buf[len++] = cmd->bioread.quality;
		break;
	case CMD_BIOMATCH:
		if (cmd->biomatch.length > OSDP_CMD_BIOMATCH_MAX_TEMPLATE_LEN) {
			LOG_ERR("Invalid BIOMATCH template length (%d)",
				cmd->biomatch.length);
			return OSDP_CP_ERR_GENERIC;
		}
		if (max_len < CMD_BIOMATCH_DATA_LEN + cmd->biomatch.length) {
			goto out_of_space;
		}
		buf[len++] = cmd->biomatch.reader;
		buf[len++] = cmd->biomatch.type;
		buf[len++] = cmd->biomatch.format;
		buf[len++] = cmd->biomatch.quality;
		bwrite_u16_le(cmd->biomatch.length, buf, &len);
		memcpy(buf + len, cmd->biomatch.data, cmd->biomatch.length);
		len += cmd->biomatch.length;
		break;
	case CMD_ACURXSIZE:
		if (max_len < CMD_ACURXSIZE_DATA_LEN) {
			goto out_of_space;
		}
		bwrite_u16_le(OSDP_PACKET_BUF_SIZE, buf, &len);
		break;
	case CMD_KEEPACTIVE:
		if (max_len < CMD_KEEPACTIVE_DATA_LEN) {
			goto out_of_space;
		}
		bwrite_u16_le(0, buf, &len);
		break;
	case CMD_FILETRANSFER:
		ret = osdp_file_cmd_tx_build(pd, buf + len, max_len);
		if (ret <= 0) {
			/* (Only) Abort file transfer on failures */
			buf[0] = CMD_ABORT;
			break;
		}
		len += ret;
		break;
	case CMD_PIVDATA:
	case CMD_GENAUTH:
	case CMD_CRAUTH:
		ret = osdp_piv_cp_cmd_build(pd, buf + len, max_len);
		if (ret <= 0) {
			osdp_piv_abort(pd);
			buf[0] = CMD_ABORT;
			break;
		}
		len += ret;
		break;
	case CMD_XWR:
		ret = osdp_trs_cmd_build(pd, cmd, buf + len, max_len - len);
		if (ret <= 0) {
			return OSDP_CP_ERR_GENERIC;
		}
		len += ret;
		break;
	case CMD_KEYSET:
		if (!sc_is_active(pd)) {
			LOG_ERR("Cannot perform KEYSET without SC!");
			return OSDP_CP_ERR_GENERIC;
		}
		if (cmd->keyset.length != 16) {
			LOG_ERR("Invalid key length");
			return OSDP_CP_ERR_GENERIC;
		}
		if (max_len < CMD_KEYSET_DATA_LEN) {
			goto out_of_space;
		}
		buf[len++] = 1; /* key type (1: SCBK) */
		buf[len++] = 16; /* key length in bytes */
		if (cmd->keyset.type == 1) { /* SCBK */
			memcpy(buf + len, cmd->keyset.data, 16);
		} else if (cmd->keyset.type == 0) { /* master_key */
			osdp_compute_scbk(pd, (uint8_t *)cmd->keyset.data,
					  buf + len);
		} else {
			LOG_ERR("Unknown key type (%d)", cmd->keyset.type);
			return OSDP_CP_ERR_GENERIC;
		}
		len += 16;
		break;
	case CMD_CHLNG:
		if (smb == NULL) {
			LOG_ERR("Invalid secure message block!");
			return OSDP_CP_ERR_GENERIC;
		}
		if (max_len < CMD_CHLNG_DATA_LEN) {
			goto out_of_space;
		}
		smb[0] = 3; /* length */
		smb[1] = SCS_11; /* type */
		smb[2] = sc_use_scbkd(pd) ? 0 : 1;
		memcpy(buf + len, pd->sc.cp_random, 8);
		len += 8;
		break;
	case CMD_SCRYPT:
		if (smb == NULL) {
			LOG_ERR("Invalid secure message block!");
			return OSDP_CP_ERR_GENERIC;
		}
		if (max_len < CMD_SCRYPT_DATA_LEN) {
			goto out_of_space;
		}
		osdp_compute_cp_cryptogram(pd);
		smb[0] = 3; /* length */
		smb[1] = SCS_13; /* type */
		smb[2] = sc_use_scbkd(pd) ? 0 : 1;
		memcpy(buf + len, pd->sc.cp_cryptogram, 16);
		len += 16;
		break;
	default:
		LOG_ERR("Unknown/Unsupported CMD: %s(%02x)",
			osdp_cmd_name(pd->cmd_id), pd->cmd_id);
		return OSDP_CP_ERR_GENERIC;
	}

	return len;

out_of_space:
	LOG_ERR("Out of buffer space to build CMD: %s(%02x); have:%d",
		osdp_cmd_name(pd->cmd_id), pd->cmd_id, max_len);
	return OSDP_CP_ERR_GENERIC;
}

/**
 * Did the PD claim CRC-16 support in its capabilities? A PD that did cannot be
 * telling us it speaks checksum when it NAKs a check character; it is telling us
 * the frame reached it corrupted.
 */
static bool cp_pd_declared_crc(struct osdp_pd *pd)
{
	const struct osdp_pd_cap *cap =
		&pd->cap[OSDP_PD_CAP_CHECK_CHARACTER_SUPPORT];

	return cap->function_code == OSDP_PD_CAP_CHECK_CHARACTER_SUPPORT &&
	       (cap->compliance_level & 0x01);
}

static bool pd_id_changed(const struct osdp_pd_id *a,
			  const struct osdp_pd_id *b)
{
	return a->version != b->version || a->model != b->model ||
	       a->vendor_code != b->vendor_code ||
	       a->serial_number != b->serial_number ||
	       a->firmware_version != b->firmware_version;
}

/* An identity is "known" once collected; a fresh PD context is all-zero. */
static bool pd_id_known(const struct osdp_pd_id *id)
{
	return id->version || id->model || id->vendor_code ||
	       id->serial_number || id->firmware_version;
}

/*
 * Only the staged and the main key are candidates, the staged one first.
 * The flags left set say which one matched; osdp_compute_session_keys()
 * keys the rest of the session from them. A handshake on SCBK-D tries
 * neither.
 */
static int cp_verify_pd_cryptogram(struct osdp_pd *pd)
{
	CLEAR_FLAG(pd, PD_FLAG_SCBK_ATTEMPT);
	CLEAR_FLAG(pd, PD_FLAG_SC_USE_STAGED);
	if (ISSET_FLAG(pd, PD_FLAG_SCBK_STAGED) && !sc_use_scbkd(pd)) {
		SET_FLAG(pd, PD_FLAG_SCBK_ATTEMPT);
		SET_FLAG(pd, PD_FLAG_SC_USE_STAGED);
		osdp_compute_session_keys(pd);
		if (osdp_verify_pd_cryptogram(pd) == 0) {
			return 0;
		}
		CLEAR_FLAG(pd, PD_FLAG_SC_USE_STAGED);
	}
	osdp_compute_session_keys(pd);
	return osdp_verify_pd_cryptogram(pd);
}

/* Hand the held KEYSET back to the app: OK when its key is now the main
 * key, FAILED when the main key stays. */
static void cp_settle_keyset(struct osdp_pd *pd,
			     enum osdp_completion_status status)
{
	const struct osdp_cmd *cmd = pd->keyset_cmd;

	osdp_drop_staged_scbk(pd);
	pd->keyset_cmd = NULL;
	cp_complete_cmd(pd, cmd, status);
}

/*
 * The first MAC-verified reply of a session whose handshake tried the
 * staged key settles it. A session on the staged key confirms it; one on
 * the main key shows the PD still holds main, so the staged key goes. A
 * failed handshake proves nothing: the PD may have confirmed the new key
 * and lost its reply, and then holds only that one.
 *
 * Nothing settles while the KEYSET carrying the staged key is queued or on
 * the wire: commands survive a restart, so that KEYSET can go out in a
 * session that matched main, and the PD stages the key only once it gets
 * it. Its completion starts a new session, which settles the key.
 */
static void cp_settle_staged_scbk(struct osdp_pd *pd)
{
	if (!ISSET_FLAG(pd, PD_FLAG_SCBK_ATTEMPT) ||
	    ISSET_FLAG(pd, PD_FLAG_KEYSET_PENDING)) {
		return;
	}
	if (ISSET_FLAG(pd, PD_FLAG_SC_USE_STAGED)) {
		memcpy(pd->sc.scbk, pd->staged_scbk, 16);
		LOG_INF("Staged SCBK confirmed");
		cp_settle_keyset(pd, OSDP_COMPLETION_OK);
	} else {
		LOG_WRN("Session on main SCBK; dropping staged SCBK");
		cp_settle_keyset(pd, OSDP_COMPLETION_FAILED);
	}
}

static int cp_decode_response(struct osdp_pd *pd, uint8_t *buf, int len)
{
	int t, ret = OSDP_CP_ERR_GENERIC, pos = 0;
	int address;
	uint32_t baud_rate;
	struct osdp_event event = {};
	struct osdp_event_mfgstat *mfgstat;

	/* Consume the reply ID byte; buf, pos and len now all describe the
	 * data block that follows it. */
	pd->reply_id = buf[0];
	buf += 1;
	len -= 1;

	switch (pd->reply_id) {
	case REPLY_ACK:
		if (len != 0) {
			break;
		}
		osdp_piv_cp_cmd_acked(pd);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_NAK:
		if (len != REPLY_NAK_DATA_LEN) {
			break;
		}
		osdp_metrics_report(pd, OSDP_METRIC_NAK);
		pd->nak_code = buf[pos];
		/* Never blind-retransmit a card command: replaying card
		 * traffic can have card-side effects (PIN retry counters,
		 * transaction state), and readers are known to NAK an
		 * unimplemented XWR sub-command with MSG_CHK. */
		if (pd->nak_code == OSDP_PD_NAK_MSG_CHK &&
		    pd->cmd_id != CMD_XWR &&
		    ISSET_FLAG(pd, PD_FLAG_CP_USE_CRC)) {
			if (!cp_pd_declared_crc(pd)) {
				LOG_INF("PD NAK'd CRC-16, falling back to checksum");
				CLEAR_FLAG(pd, PD_FLAG_CP_USE_CRC);
				ret = OSDP_CP_ERR_RETRY_CMD;
				break;
			}
			/**
			 * The PD does CRC-16 and said so; downgrading the link
			 * would only make the next frame unreadable too. Take it
			 * at its word -- the frame was corrupted -- and resend.
			 */
			/* The retry funnel in cp_phy_state_update() counts
			 * this against the shared retry budget. */
			if (pd->phy_retry_count < OSDP_CMD_MAX_RETRIES) {
				LOG_WRN("PD NAK'd our check character for CMD: "
					"%s(%02x); resending (%d)",
					osdp_cmd_name(pd->cmd_id), pd->cmd_id,
					pd->phy_retry_count + 1);
				ret = OSDP_CP_ERR_RETRY_CMD;
				break;
			}
		}
		LOG_WRN("PD replied with NAK(%d) for CMD: %s(%02x)",
			pd->nak_code, osdp_cmd_name(pd->cmd_id), pd->cmd_id);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_PDID: {
		struct osdp_pd_id prev;

		if (len != REPLY_PDID_DATA_LEN) {
			break;
		}
		prev = pd->id;
		pd->id.vendor_code = bread_u24_le(buf, &pos);
		pd->id.model = buf[pos++];
		pd->id.version = buf[pos++];
		pd->id.serial_number = bread_u32_le(buf, &pos);
		pd->id.firmware_version = bread_u24_be(buf, &pos);
		/* Report the identity only when it is new or has changed since
		 * last collected; pd->id persists across reconnects and starts
		 * zeroed, so a same-id reconnect stays silent. A change away
		 * from an already-known identity means a different device is
		 * answering this address -- worth a warning. */
		if (pd_id_changed(&prev, &pd->id)) {
			if (pd_id_known(&prev) && sc_was_established(pd)) {
				LOG_EM("PD ID changed on a slot that ran a"
				       " secure channel; has this PD been"
				       " swapped?");
			} else if (pd_id_known(&prev)) {
				LOG_WRN("PD ID changed since last contact");
			}
			notify_pd_id(pd);
		}
		ret = OSDP_CP_ERR_NONE;
		break;
	}
	case REPLY_PDCAP:
		if ((len % REPLY_PDCAP_ENTITY_LEN) != 0) {
			LOG_ERR("PDCAP response length is not a multiple of 3");
			return OSDP_CP_ERR_GENERIC;
		}
		while (pos < len) {
			t = buf[pos++]; /* func_code */
			if (t >= OSDP_PD_CAP_SENTINEL) {
				break;
			}
			pd->cap[t].function_code = t;
			pd->cap[t].compliance_level = buf[pos++];
			pd->cap[t].num_items = buf[pos++];
			LOG_DBG("Reports capability '%s' (%d/%d)",
				cp_get_cap_name(pd->cap[t].function_code),
				pd->cap[t].compliance_level,
				pd->cap[t].num_items);
		}

		/* Get peer RX buffer size */
		t = OSDP_PD_CAP_RECEIVE_BUFFERSIZE;
		if ((int)pd->cap[t].function_code == t) {
			pd->peer_rx_size = pd->cap[t].compliance_level;
			pd->peer_rx_size |= (uint32_t)pd->cap[t].num_items << 8;
		}

		/* post-capabilities hooks */
		t = OSDP_PD_CAP_COMMUNICATION_SECURITY;
		if (pd->cap[t].compliance_level & 0x01) {
			SET_FLAG(pd, PD_FLAG_SC_CAPABLE);
		} else {
			CLEAR_FLAG(pd, PD_FLAG_SC_CAPABLE);
		}

		/* Check checksum/CRC support capability */
		t = OSDP_PD_CAP_CHECK_CHARACTER_SUPPORT;
		if ((int)pd->cap[t].function_code == t) {
			if (pd->cap[t].compliance_level & 0x01) {
				SET_FLAG(pd, PD_FLAG_CP_USE_CRC);
			} else {
				CLEAR_FLAG(pd, PD_FLAG_CP_USE_CRC);
			}
		}

		/* Check for Transparent Reader Support */
		t = OSDP_PD_CAP_SMART_CARD_SUPPORT;
		if (pd->cap[t].compliance_level & 0x01) {
			SET_FLAG(pd, PD_FLAG_TRS_CAPABLE);
		} else {
			CLEAR_FLAG(pd, PD_FLAG_TRS_CAPABLE);
		}
		osdp_trs_scan_note_capability(pd);

		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_OSTATR:
		t = OSDP_PD_CAP_OUTPUT_CONTROL;

		if (len != pd->cap[t].num_items ||
		    len > OSDP_STATUS_REPORT_MAX_LEN) {
			LOG_ERR("Invalid output status report length %d", len);
			return OSDP_CP_ERR_GENERIC;
		}
		event.type = OSDP_EVENT_STATUS;
		event.status.type = OSDP_STATUS_REPORT_OUTPUT;
		event.status.nr_entries = len;
		memcpy(event.status.report, buf + pos, len);
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_ISTATR:
		t = OSDP_PD_CAP_CONTACT_STATUS_MONITORING;

		if (len != pd->cap[t].num_items ||
		    len > OSDP_STATUS_REPORT_MAX_LEN) {
			LOG_ERR("Invalid input status report length %d", len);
			return OSDP_CP_ERR_GENERIC;
		}
		event.type = OSDP_EVENT_STATUS;
		event.status.type = OSDP_STATUS_REPORT_INPUT;
		event.status.nr_entries = len;
		memcpy(event.status.report, buf + pos, len);
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_LSTATR:
		if (len != REPLY_LSTATR_DATA_LEN) {
			break;
		}
		event.type = OSDP_EVENT_STATUS;
		event.status.type = OSDP_STATUS_REPORT_LOCAL;
		event.status.nr_entries = 2;
		event.status.report[0] = buf[pos++];
		event.status.report[1] = buf[pos++];
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_RSTATR:
		t = OSDP_PD_CAP_READERS;
		if (len != pd->cap[t].num_items ||
		    len > OSDP_STATUS_REPORT_MAX_LEN) {
			LOG_ERR("Invalid reader status report length %d", len);
			return OSDP_CP_ERR_GENERIC;
		}
		event.type = OSDP_EVENT_STATUS;
		event.status.type = OSDP_STATUS_REPORT_READER;
		event.status.nr_entries = len;
		memcpy(event.status.report, buf + pos, len);
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_COM:
		if (len != REPLY_COM_DATA_LEN) {
			break;
		}
		address = buf[pos++];
		baud_rate = bread_u32_le(buf, &pos);
		/* A PD that keeps its line speed may be on one OSDP does not
		 * name. */
		if (address >= 0x7F ||
		    (!osdp_baud_rate_is_valid(baud_rate) &&
		     baud_rate != pd->baud_rate)) {
			LOG_ERR("COMSET responded with invalid ID:%d "
				"Baud:%" PRIu32, address, baud_rate);
			break;
		}
		pd->address = address;
		pd->baud_rate = baud_rate;
		LOG_INF("COMSET responded with ID:%d Baud:%" PRIu32,
			pd->address, pd->baud_rate);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_KEYPAD:
		if (len < REPLY_KEYPAD_DATA_LEN) {
			break;
		}
		event.type = OSDP_EVENT_KEYPRESS;
		event.keypress.reader_no = buf[pos++];
		event.keypress.length = buf[pos++];
		if (event.keypress.length != (len - REPLY_KEYPAD_DATA_LEN) ||
		    event.keypress.length > OSDP_EVENT_KEYPRESS_MAX_DATALEN) {
			break;
		}
		memcpy(event.keypress.data, buf + pos, event.keypress.length);
		cp_dispatch_event(pd, &event);
		osdp_trs_scan_note_activity(pd);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_RAW:
		if (len < REPLY_RAW_DATA_LEN) {
			break;
		}
		event.type = OSDP_EVENT_CARDREAD;
		event.cardread.reader_no = buf[pos++];
		event.cardread.format = buf[pos++];
		event.cardread.length = bread_u16_le(buf, &pos);
		event.cardread.direction = 0; /* un-specified */
		t = BITS_TO_BYTES(event.cardread.length);
		if (t != (len - REPLY_RAW_DATA_LEN) ||
		    t > OSDP_EVENT_CARDREAD_MAX_DATALEN) {
			break;
		}
		memcpy(event.cardread.data, buf + pos, t);
		cp_dispatch_event(pd, &event);
		osdp_trs_scan_note_activity(pd);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_FMT:
		/*
		 * LibOSDP does not support osdp_FMT: its Character Count is
		 * underspecified (see
		 * https://github.com/osdp-dev/libosdp/issues/206), so the reply
		 * is dropped and no event is raised.
		 */
		LOG_WRN("Ignoring unsupported reply osdp_FMT");
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_BUSY:
		/* PD busy; signal upper layer to retry command */
		if (len != 0) {
			break;
		}
		ret = OSDP_CP_ERR_RETRY_CMD;
		break;
	case REPLY_PIVDATAR:
	case REPLY_GENAUTHR:
	case REPLY_CRAUTHR:
		t = osdp_piv_cp_reply_consume(pd, buf, len, &event);
		if (t < 0) {
			break;
		}
		if (t > 0) {
			cp_dispatch_event(pd, &event);
			osdp_piv_cp_reply_finish(pd);
		}
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_MFGREP:
		if (len < REPLY_MFGREP_DATA_LEN) {
			break;
		}
		event.type = OSDP_EVENT_MFGREP;
		event.mfgrep.vendor_code = bread_u24_le(buf, &pos);
		event.mfgrep.length = len - REPLY_MFGREP_DATA_LEN;
		if (event.mfgrep.length > OSDP_EVENT_MFGREP_MAX_DATALEN) {
			break;
		}
		memcpy(event.mfgrep.data, buf + pos, event.mfgrep.length);
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_MFGSTATR:
	case REPLY_MFGERRR:
		/* These replies carry no vendor code; the payload is entirely
		 * vendor defined and may be empty.
		 */
		if (len > OSDP_EVENT_MFGSTAT_MAX_DATALEN) {
			break;
		}
		if (pd->reply_id == REPLY_MFGSTATR) {
			event.type = OSDP_EVENT_MFGSTATR;
			mfgstat = &event.mfgstatr;
		} else {
			event.type = OSDP_EVENT_MFGERRR;
			mfgstat = &event.mfgerrr;
		}
		mfgstat->length = len;
		memcpy(mfgstat->data, buf + pos, mfgstat->length);
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_BIOREADR:
		if (is_bioreadr_multipart(pd)) {
			t = osdp_bio_cp_reply_consume(pd, buf, len, &event);
			if (t < 0) {
				break;
			}
			if (t > 0) {
				cp_dispatch_event(pd, &event);
				osdp_bio_cp_reply_finish(pd);
			}
			ret = OSDP_CP_ERR_NONE;
			break;
		}
		if (len < REPLY_BIOREADR_DATA_LEN) {
			break;
		}
		event.type = OSDP_EVENT_BIOREADR;
		event.bioreadr.reader = buf[pos++];
		event.bioreadr.status = buf[pos++];
		event.bioreadr.type = buf[pos++];
		event.bioreadr.quality = buf[pos++];
		event.bioreadr.length = bread_u16_le(buf, &pos);
		if (event.bioreadr.length != len - REPLY_BIOREADR_DATA_LEN ||
		    event.bioreadr.length > OSDP_EVENT_BIOREADR_MAX_TEMPLATE_LEN) {
			LOG_ERR("BIOREADR template length error (%d)",
				event.bioreadr.length);
			break;
		}
		memcpy(event.bioreadr.data, buf + pos, event.bioreadr.length);
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_BIOMATCHR:
		if (len != REPLY_BIOMATCHR_DATA_LEN) {
			break;
		}
		event.type = OSDP_EVENT_BIOMATCHR;
		event.biomatchr.reader = buf[pos++];
		event.biomatchr.status = buf[pos++];
		event.biomatchr.score = buf[pos++];
		cp_dispatch_event(pd, &event);
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_FTSTAT:
		ret = osdp_file_cmd_stat_decode(pd, buf + pos, len);
		break;
	case REPLY_XRD:
		if (!trs_active(pd)) {
			/* A reader may announce a card in its field as an XRD
			 * poll response with no session open (v2.2 sections
			 * 5.11, 7.26.2, 7.26.8); that sighting is for the app.
			 * Every other out-of-session XRD (a reader left in
			 * transparent mode after a failed teardown or a CP
			 * restart) is shrugged off rather than cycling the PD
			 * offline. */
			ret = osdp_trs_reply_decode(pd, buf + pos, len, &event);
			if (ret == OSDP_TRS_REPLY_ACTION_DISPATCH &&
			    (event.trs.reply == OSDP_TRS_REPLY_CARD_INFO ||
			     event.trs.reply == OSDP_TRS_REPLY_CARD_PRESENT)) {
				cp_dispatch_event(pd, &event);
			} else {
				LOG_WRN("Ignoring REPLY_XRD outside a TRS session");
			}
			ret = OSDP_CP_ERR_NONE;
			break;
		}
		ret = osdp_trs_reply_decode(pd, buf + pos, len, &event);
		if (ret < 0) {
			break;
		}
		pd->trs.reply_error =
			ret == OSDP_TRS_REPLY_ACTION_DISPATCH_ERROR;
		pd->trs.reply_unanswered =
			ret == OSDP_TRS_REPLY_ACTION_NONE ||
			!cp_trs_reply_answers(pd->active_cmd, event.trs.reply);
		if (ret != OSDP_TRS_REPLY_ACTION_NONE) {
			cp_dispatch_event(pd, &event);
		}
		if (pd->cmd_id == CMD_POLL &&
		    ret != OSDP_TRS_REPLY_ACTION_NONE &&
		    cp_trs_reply_answers(pd->trs.answer_cmd, event.trs.reply)) {
			cp_trs_settle_answer(pd, pd->trs.reply_error ?
						 OSDP_COMPLETION_FAILED :
						 OSDP_COMPLETION_OK);
		}
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_CCRYPT:
		if (!osdp_sc_accept_reply(pd, REPLY_CCRYPT)) {
			LOG_EM("Out of order REPLY_CCRYPT; has PD gone rogue?");
			break;
		}
		if (len != REPLY_CCRYPT_DATA_LEN) {
			break;
		}
		memcpy(pd->sc.pd_client_uid, buf + pos, 8);
		memcpy(pd->sc.pd_random, buf + pos + 8, 8);
		memcpy(pd->sc.pd_cryptogram, buf + pos + 16, 16);
		pos += 32;
		if (cp_verify_pd_cryptogram(pd) != 0) {
			LOG_ERR("Failed to verify PD cryptogram");
			return OSDP_CP_ERR_APP;
		}
		ret = OSDP_CP_ERR_NONE;
		break;
	case REPLY_RMAC_I:
		if (!osdp_sc_accept_reply(pd, REPLY_RMAC_I)) {
			LOG_EM("Out of order REPLY_RMAC_I; has PD gone rogue?");
			break;
		}
		if (len != REPLY_RMAC_I_DATA_LEN) {
			break;
		}
		if (osdp_verify_rmac_i(pd, buf + pos) != 0) {
			LOG_ERR("Failed to verify RMAC_I");
			return OSDP_CP_ERR_APP;
		}
		ret = OSDP_CP_ERR_NONE;
		break;
	default:
		LOG_WRN("Unknown reply %s(%02x)", osdp_reply_name(pd->reply_id),
			pd->reply_id);
		return OSDP_CP_ERR_UNKNOWN;
	}

	if (ret != OSDP_CP_ERR_NONE) {
		LOG_ERR("Failed to decode REPLY: %s(%02x) for CMD: %s(%02x)",
			osdp_reply_name(pd->reply_id), pd->reply_id,
			osdp_cmd_name(pd->cmd_id), pd->cmd_id);
	}

	if (pd->cmd_id != CMD_POLL ||
	    (pd->cmd_id == CMD_POLL && pd->reply_id != REPLY_ACK)) {
		LOG_DBG("CMD: %s(%02x) REPLY: %s(%02x)",
			osdp_cmd_name(pd->cmd_id), pd->cmd_id,
			osdp_reply_name(pd->reply_id), pd->reply_id);
	}

	return ret;
}

/* Build + finalize the outgoing command into the staging buffer. Leaves
 * the wire bytes parked in pd->packet_buf[0..packet_buf_len) ready for
 * osdp_phy_send_packet() to queue on the channel. Must run exactly once
 * per command — osdp_phy_finalize_packet() advances sc.c_mac and the
 * sequence number. */
static int cp_build_packet(struct osdp_pd *pd)
{
	int ret, rc = OSDP_CP_ERR_GENERIC;
	int packet_buf_size = get_tx_buf_size(pd);
	struct osdp_cmd local_keyset_cmd;
	const struct osdp_cmd *cmd = pd->active_cmd;
	uint8_t *buf = osdp_tx_staging_buf(pd);

	pd->packet_buf = buf;
	memset(&local_keyset_cmd, 0, sizeof(local_keyset_cmd));

	ret = osdp_phy_packet_init(pd, buf, packet_buf_size);
	if (ret < 0) {
		goto out;
	}
	pd->packet_buf_len = ret;

	if (pd->state == OSDP_CP_STATE_SET_SCBK && pd->cmd_id == CMD_KEYSET) {
		fill_local_keyset_cmd(pd, &local_keyset_cmd);
		cmd = &local_keyset_cmd;
	}

	ret = cp_build_command(pd, cmd, buf, packet_buf_size);
	if (ret < 0) {
		goto out;
	}
	pd->packet_buf_len += ret;

	ret = osdp_phy_finalize_packet(pd, buf, pd->packet_buf_len,
				       packet_buf_size);
	if (ret < 0) {
		goto out;
	}
	pd->packet_buf_len = ret;
	rc = OSDP_CP_ERR_NONE;
out:
	/* Holds a copy of the SCBK on the SET_SCBK path. */
	osdp_fill_zeros(&local_keyset_cmd, sizeof(local_keyset_cmd));
	return rc;
}

/* The replies that answer each command, by ID alone. */
static bool cp_reply_answers_cmd(int cmd_id, int reply_id)
{
	switch (cmd_id) {
	case CMD_ID:
		return reply_id == REPLY_PDID;
	case CMD_CAP:
		return reply_id == REPLY_PDCAP;
	case CMD_CHLNG:
		return reply_id == REPLY_CCRYPT;
	case CMD_SCRYPT:
		return reply_id == REPLY_RMAC_I;
	default:
		break;
	}

	/* An ACK answers all the rest. Where the command asks for data, the PD
	 * sends that on a later poll. */
	if (reply_id == REPLY_ACK) {
		return true;
	}

	switch (cmd_id) {
	case CMD_POLL:
		return reply_id == REPLY_LSTATR ||
		       reply_id == REPLY_ISTATR ||
		       reply_id == REPLY_OSTATR ||
		       reply_id == REPLY_RSTATR ||
		       reply_id == REPLY_MFGREP ||
		       reply_id == REPLY_MFGSTATR ||
		       reply_id == REPLY_MFGERRR ||
		       reply_id == REPLY_BIOREADR ||
		       reply_id == REPLY_BIOMATCHR ||
		       reply_id == REPLY_PIVDATAR ||
		       reply_id == REPLY_GENAUTHR ||
		       reply_id == REPLY_CRAUTHR ||
		       reply_id == REPLY_RAW ||
		       reply_id == REPLY_KEYPAD ||
		       reply_id == REPLY_XRD;
	case CMD_FILETRANSFER:
		return reply_id == REPLY_FTSTAT;
	case CMD_COMSET:
		return reply_id == REPLY_COM;
	case CMD_MFG:
		return reply_id == REPLY_MFGREP ||
		       reply_id == REPLY_MFGSTATR ||
		       reply_id == REPLY_MFGERRR;
	case CMD_BIOREAD:
		return reply_id == REPLY_BIOREADR;
	case CMD_BIOMATCH:
		return reply_id == REPLY_BIOMATCHR;
	case CMD_PIVDATA:
		return reply_id == REPLY_PIVDATAR;
	case CMD_GENAUTH:
		return reply_id == REPLY_GENAUTHR;
	case CMD_CRAUTH:
		return reply_id == REPLY_CRAUTHR;
	case CMD_LSTAT:
		return reply_id == REPLY_LSTATR;
	case CMD_ISTAT:
		return reply_id == REPLY_ISTATR;
	case CMD_OSTAT:
	case CMD_OUT:
		return reply_id == REPLY_OSTATR;
	case CMD_RSTAT:
		return reply_id == REPLY_RSTATR;
	case CMD_XWR:
		return reply_id == REPLY_XRD;
	default:
		return false;
	}
}

/*
 * Nothing in a reply may be acted on before it passes this: a reply to some
 * other command is no reply to this one, however well formed. Any command may
 * be refused or put off; what that means for it is for state_check_reply().
 */
static bool cp_reply_is_expected(int cmd_id, int reply_id)
{
	return reply_id == REPLY_NAK || reply_id == REPLY_BUSY ||
	       cp_reply_answers_cmd(cmd_id, reply_id);
}

static int cp_process_reply(struct osdp_pd *pd)
{
	bool sc_was_active = sc_is_active(pd);
	uint8_t *buf;
	int err, len = 0;

	err = osdp_phy_check_packet(pd);
	if (err == OSDP_ERR_PKT_NONE) {
		len = osdp_phy_decode_packet(pd, &buf);
		/* A reply the secure channel rejects fails in the decoder,
		 * and needs the same handling as one the check rejects. */
		if (len < 0) {
			err = len;
		}
	}

	/* The phy ends a session whose MAC or encryption no longer checks
	 * out on its own; the app hears of it before the reply is acted on. */
	if (sc_was_active && !sc_is_active(pd)) {
		notify_sc_status(pd);
	}

	/* Translate phy error codes to CP errors */
	switch (err) {
	case OSDP_ERR_PKT_NONE:
		break;
	case OSDP_ERR_PKT_WAIT:
	case OSDP_ERR_PKT_NO_DATA:
		return OSDP_CP_ERR_NO_DATA;
	case OSDP_ERR_PKT_BUSY:
		/* Recorded so the retry-exhaustion path can tell a busy PD
		 * from a dead one; a BUSY never reaches the decoder. */
		pd->reply_id = REPLY_BUSY;
		return OSDP_CP_ERR_RETRY_CMD;
	case OSDP_ERR_PKT_CRC:
		/* Damaged on the wire: send the command again with the same
		 * sequence number, and the PD repeats its reply (v2.2 section
		 * 7.1). A PD whose replies keep failing runs out the retry
		 * budget and goes offline as before. */
		return OSDP_CP_ERR_RETRY_CMD;
	case OSDP_ERR_PKT_NACK:
		if (pd->nak_code == OSDP_PD_NAK_SEQ_NUM) {
			LOG_WRN("NAK(SEQ_NUM); link out of sync; "
				"resetting connection");
			make_request(pd, CP_REQ_LINK_RESET);
			return OSDP_CP_ERR_SEQ_NUM;
		}
		if (pd->nak_code == OSDP_PD_NAK_SC_COND &&
		    pd->state != OSDP_CP_STATE_SC_CHLNG &&
		    pd->state != OSDP_CP_STATE_SC_SCRYPT) {
			/* The session is unusable: the reply was unMAC'd, or
			 * its MAC did not check out. Nothing in it can be
			 * trusted, but its arrival is reason enough to redo
			 * the handshake rather than sit out the offline
			 * dwell. A handshake reply is different: the
			 * handshake itself failed, and the state tables pick
			 * what follows, so restarting it here would retry
			 * that failure without end. */
			LOG_WRN("Secure channel is out of step; restarting it");
			make_request(pd, CP_REQ_RESTART_SC);
		}
		/* Other NACKs: CP cannot do anything about an invalid reply from a PD.
		 * Default to going offline and retrying after a while. The reason for
		 * this failure was probably better logged by lower layers.
		 */
		__fallthrough;
	default:
		return OSDP_CP_ERR_GENERIC;
	}

	if (len <= 0) {
		return OSDP_CP_ERR_GENERIC;
	}

	/* Set by the phy only once a reply's MAC checks out, so never on
	 * RMAC_I (SCS_14) or a plaintext BUSY. */
	if (ISSET_FLAG(pd, PD_FLAG_PKT_SC_VERIFIED)) {
		cp_settle_staged_scbk(pd);
	}

	if (!cp_reply_is_expected(pd->cmd_id, buf[0])) {
		if (pd->cmd_id == CMD_POLL &&
		    is_ignore_unsolicited_messages(pd)) {
			LOG_DBG("Ignoring unsolicited REPLY: %s(%02x)",
				osdp_reply_name(buf[0]), buf[0]);
			pd->reply_id = buf[0];
			return OSDP_CP_ERR_NONE;
		}
		LOG_ERR("Unexpected REPLY: %s(%02x) for CMD: %s(%02x)",
			osdp_reply_name(buf[0]), buf[0],
			osdp_cmd_name(pd->cmd_id), pd->cmd_id);
		pd->reply_id = REPLY_INVALID;
		return OSDP_CP_ERR_APP;
	}

	return cp_decode_response(pd, buf, len);
}

static inline bool cp_sc_should_retry(struct osdp_pd *pd)
{
	return (sc_is_capable(pd) && !sc_is_active(pd) &&
		osdp_millis_since(pd->sc_tstamp) > OSDP_PD_SC_RETRY_MS);
}

static int cp_translate_cmd(struct osdp_pd *pd, const struct osdp_cmd *cmd)
{
	switch (cmd->id) {
	case OSDP_CMD_OUTPUT:
		return CMD_OUT;
	case OSDP_CMD_LED:
		return CMD_LED;
	case OSDP_CMD_BUZZER:
		return CMD_BUZ;
	case OSDP_CMD_TEXT:
		return CMD_TEXT;
	case OSDP_CMD_TDSET:
		return CMD_TDSET;
	case OSDP_CMD_COMSET:
		return CMD_COMSET;
	case OSDP_CMD_MFG:
		return CMD_MFG;
	case OSDP_CMD_BIOREAD:
		return CMD_BIOREAD;
	case OSDP_CMD_BIOMATCH:
		return CMD_BIOMATCH;
	case OSDP_CMD_XWR:
		return CMD_XWR;
	case OSDP_CMD_STATUS:
		switch (cmd->status.type) {
		case OSDP_STATUS_REPORT_INPUT:
			return CMD_ISTAT;
		case OSDP_STATUS_REPORT_OUTPUT:
			return CMD_OSTAT;
		case OSDP_STATUS_REPORT_LOCAL:
			return CMD_LSTAT;
		case OSDP_STATUS_REPORT_READER:
			return CMD_RSTAT;
		default:
			return -1;
		}
	case OSDP_CMD_KEYSET:
		if (cmd->keyset.type != 1 || !sc_is_active(pd)) {
			return -1;
		} else {
			return CMD_KEYSET;
		}
	case OSDP_CMD_FILE_TX:
		/**
		 * This external command is handled as multiple command from
		 * osdp_file.c and it maintains it's own state. This means we
		 * should never reach here unless something is wrong.
		 */
		__fallthrough;
	default:
		BUG();
	}

	return -1;
}

/*
 * The install-mode KEYSET sends the main key and commits it on both sides
 * directly, so a staged key left beside it could later confirm itself over
 * the key just provisioned.
 */
static void fill_local_keyset_cmd(struct osdp_pd *pd, struct osdp_cmd *cmd)
{
	cp_settle_keyset(pd, OSDP_COMPLETION_FAILED);
	cmd->id = OSDP_CMD_KEYSET;
	cmd->keyset.type = 1;
	cmd->keyset.length = sizeof(pd->sc.scbk);
	memcpy(cmd->keyset.data, pd->sc.scbk, sizeof(pd->sc.scbk));
}

/*
 * States in which this PD owns the shared bus: a command is being built,
 * its finalized bytes are still waiting for the transport to accept them,
 * or a reply is outstanding. SEND_CMD_WAIT belongs here -- the packet is
 * already finalized (sequence number and SC MAC advanced) and parked in
 * pd->packet_buf, so no other PD may take the bus, and state_update() must
 * keep re-entering the phy FSM to retry the send.
 */
static inline bool cp_phy_bus_is_busy(struct osdp_pd *pd)
{
	return (pd->phy_state == OSDP_CP_PHY_STATE_SEND_CMD ||
		pd->phy_state == OSDP_CP_PHY_STATE_SEND_CMD_WAIT ||
		pd->phy_state == OSDP_CP_PHY_STATE_REPLY_WAIT);
}

static inline bool cp_phy_running(struct osdp_pd *pd)
{
	return cp_phy_bus_is_busy(pd) ||
	       pd->phy_state == OSDP_CP_PHY_STATE_WAIT ||
	       pd->phy_state == OSDP_CP_PHY_STATE_RETRY_CMD;
}

static inline bool cp_phy_kick(struct osdp_pd *pd)
{
	if (pd->phy_state == OSDP_CP_PHY_STATE_IDLE) {
		pd->phy_state = OSDP_CP_PHY_STATE_SEND_CMD;
		return true;
	}
	return false;
}

static void cp_phy_state_done(struct osdp_pd *pd)
{
	/* called when we have a valid response from the PD */
	if (sc_is_active(pd)) {
		pd->sc_tstamp = osdp_millis_now();
	}
	pd->phy_retry_count = 0;
	pd->phy_state = OSDP_CP_PHY_STATE_DONE;
}

static void cp_phy_state_wait(struct osdp_pd *pd, uint32_t wait_ms)
{
	pd->wait_ms = wait_ms;
	pd->phy_tstamp = osdp_millis_now();
	pd->phy_state = OSDP_CP_PHY_STATE_WAIT;
}

static uint32_t cp_calculate_transmit_time(struct osdp_pd* pd)
{
	/* An app may leave the rate unset; allow for the slowest one then. */
	uint32_t baud_rate = pd->baud_rate ? pd->baud_rate : 9600;

	return (pd->packet_buf_len * 10000U + baud_rate - 1) / baud_rate;
}

static int cp_phy_state_update(struct osdp_pd *pd)
{
	int rc, ret = OSDP_CP_ERR_DEFER;

	switch (pd->phy_state) {
	case OSDP_CP_PHY_STATE_DONE:
	case OSDP_CP_PHY_STATE_IDLE:
		ret = OSDP_CP_ERR_NONE;
		break;
	case OSDP_CP_PHY_STATE_ERR:
	case OSDP_CP_PHY_STATE_UNSENT:
		ret = OSDP_CP_ERR_GENERIC;
		break;
	case OSDP_CP_PHY_STATE_WAIT:
		if (osdp_millis_since(pd->phy_tstamp) < pd->wait_ms) {
			return OSDP_CP_ERR_DEFER;
		}
		pd->phy_state = OSDP_CP_PHY_STATE_RETRY_CMD;
		return OSDP_CP_ERR_DEFER;
	case OSDP_CP_PHY_STATE_RETRY_CMD: {
		struct osdp_channel *channel = &pd_to_osdp(pd)->channel;

		/*
		 * A retry must repeat the command in its original form (v2.2
		 * sections 5.4 and 7.19): rewind the sequence number so the
		 * rebuild below goes out with the one the original carried.
		 * Rebuilding under SC yields the same bytes since the MAC
		 * chain only advances when a MAC'd reply is accepted.
		 */
		if (channel->flush)
			channel->flush(channel->data);
		pd->seq_number = pd->phy_tx_seq - 1;
		pd->phy_state = OSDP_CP_PHY_STATE_SEND_CMD;
	}
		__fallthrough;
	case OSDP_CP_PHY_STATE_SEND_CMD:
		/* Until this command is answered, there is no reply to judge
		 * it by; the last one belongs to the command before. */
		pd->reply_id = REPLY_INVALID;
		if (cp_build_packet(pd)) {
			LOG_ERR("Failed to build packet for CMD: %s(%02x)",
				osdp_cmd_name(pd->cmd_id), pd->cmd_id);
			pd->phy_state = OSDP_CP_PHY_STATE_UNSENT;
			return OSDP_CP_ERR_GENERIC;
		}
		pd->phy_state = OSDP_CP_PHY_STATE_SEND_CMD_WAIT;
		__fallthrough;
	case OSDP_CP_PHY_STATE_SEND_CMD_WAIT:
		rc = osdp_phy_send_packet(pd, pd->packet_buf,
					  pd->packet_buf_len);
		if (rc == OSDP_ERR_PKT_WAIT_TX) {
			/* Channel not ready; retry the same finalized bytes
			 * on the next refresh. */
			return OSDP_CP_ERR_DEFER;
		}
		if (rc < 0) {
			LOG_ERR("Failed to send packet for CMD: %s(%02x)",
				osdp_cmd_name(pd->cmd_id), pd->cmd_id);
			goto error;
		}
		osdp_metrics_report(pd, OSDP_METRIC_COMMAND);
		ret = OSDP_CP_ERR_INPROG;
		/* Before the reset below, which clears packet_buf_len. */
		pd->resp_timeout_ms = OSDP_RESP_TOUT_MS + cp_calculate_transmit_time(pd);
		osdp_phy_state_reset(pd, false);
		pd->phy_state = OSDP_CP_PHY_STATE_REPLY_WAIT;
		pd->phy_tstamp = osdp_millis_now();
		break;
	case OSDP_CP_PHY_STATE_REPLY_WAIT:
		rc = cp_process_reply(pd);
		if (IS_ENABLED(OPT_OSDP_RX_ZERO_COPY)) {
			osdp_phy_release_packet(pd);
		}
		if (rc == OSDP_CP_ERR_NONE || rc == OSDP_CP_ERR_APP) {
			pd->tstamp = osdp_millis_now();
			osdp_phy_progress_sequence(pd);
		}
		if (rc == OSDP_CP_ERR_NONE || rc == OSDP_CP_ERR_SEQ_NUM) {
			cp_phy_state_done(pd);
			return OSDP_CP_ERR_NONE;
		}
		if (rc == OSDP_CP_ERR_GENERIC || rc == OSDP_CP_ERR_UNKNOWN ||
		    rc == OSDP_CP_ERR_APP) {
			goto error;
		}
		if (rc == OSDP_CP_ERR_RETRY_CMD) {
			if (pd->phy_retry_count >= OSDP_CMD_MAX_RETRIES) {
				LOG_ERR("Retry budget exhausted for CMD: "
					"%s(%02x); giving up",
					osdp_cmd_name(pd->cmd_id), pd->cmd_id);
				cp_phy_state_done(pd);
				return OSDP_CP_ERR_NONE;
			}
			pd->phy_retry_count += 1;
			cp_phy_state_wait(pd, OSDP_CMD_RETRY_WAIT_MS);
			return OSDP_CP_ERR_DEFER;
		}
		if (osdp_millis_since(pd->phy_tstamp) > pd->resp_timeout_ms) {
			if (pd->phy_retry_count < OSDP_CMD_MAX_RETRIES) {
				pd->phy_retry_count += 1;
				LOG_DBG("No response in %dms; probing (%d)",
					(int)pd->resp_timeout_ms,
					pd->phy_retry_count);
				cp_phy_state_wait(pd, OSDP_CMD_RETRY_WAIT_MS);
				return OSDP_CP_ERR_DEFER;
			}
			LOG_ERR("Response timeout for CMD: %s(%02x)",
				osdp_cmd_name(pd->cmd_id), pd->cmd_id);
			goto error;
		}
		ret = OSDP_CP_ERR_INPROG;
		break;
	}

	return ret;
error:
	pd->phy_state = OSDP_CP_PHY_STATE_ERR;
	return OSDP_CP_ERR_GENERIC;
}

static const char *state_get_name(enum osdp_cp_state_e state)
{
	switch (state) {
	case OSDP_CP_STATE_INIT:
		return "ID-Request";
	case OSDP_CP_STATE_CAPDET:
		return "Cap-Detect";
	case OSDP_CP_STATE_SC_CHLNG:
		return "SC-Chlng";
	case OSDP_CP_STATE_SC_SCRYPT:
		return "SC-Scrypt";
	case OSDP_CP_STATE_SET_SCBK:
		return "SC-SetSCBK";
	case OSDP_CP_STATE_ONLINE:
		return "Online";
	case OSDP_CP_STATE_OFFLINE:
		return "Offline";
	case OSDP_CP_STATE_DISABLED:
		return "Disabled";
	case OSDP_CP_STATE_TRS_SETUP:
		return "TRS-Setup";
	case OSDP_CP_STATE_TRS_RUN:
		return "TRS-Run";
	default:
		BUG();
	}
}

/*
 * Set a dequeued command up as the active command and return the wire cmd_id to
 * send for it, or -1 if it could not be translated (then it is completed FAILED).
 */
static int cp_setup_active_cmd(struct osdp_pd *pd, const struct osdp_cmd *cmd)
{
	int ret;

	ret = cp_translate_cmd(pd, cmd);
	if (cmd->flags & OSDP_CMD_FLAG_BROADCAST) {
		SET_FLAG(pd, PD_FLAG_PKT_BROADCAST);
	}
	if (ret < 0) {
		cp_complete_cmd(pd, cmd, OSDP_COMPLETION_FAILED);
		pd->active_cmd = NULL;
	} else {
		pd->active_cmd = cmd;
	}
	cp_cmd_free(pd, cmd);
	return ret;
}

/* Consume a command the library handles itself; nothing goes on the wire */
static void cp_discard_cmd(struct osdp_pd *pd, const struct osdp_cmd *cmd,
			   enum osdp_completion_status status)
{
	cp_complete_cmd(pd, cmd, status);
	cp_cmd_free(pd, cmd);
	pd->active_cmd = NULL;
}

/*
 * A session that died before reaching its STOP leaves the rest of its band
 * queued behind it with no session left to run in. Drop it, up to and including
 * the STOP that would have closed it, so that whatever the app queued after the
 * band runs as it would have.
 */
static void cp_flush_trs_band(struct osdp_pd *pd)
{
	queue_t drain = pd->cmd_queue;
	queue_t kept;
	const struct osdp_cmd *cmd;
	queue_node_t *node;
	bool stop_seen = false;

	/*
	 * Detach before completing: a completion may submit, and its command
	 * belongs after the band, not inside it. What survives the band is
	 * re-queued ahead of anything submitted meanwhile, so the app's
	 * ordering is preserved.
	 */
	queue_init(&pd->cmd_queue);
	queue_init(&kept);

	while (!stop_seen && queue_dequeue(&drain, &node) == 0) {
		cmd = CONTAINER_OF(node, struct osdp_cmd, _node);
		stop_seen = cp_cmd_is_trs(cmd, OSDP_TRS_CMD_STOP);
		cp_complete_cmd(pd, cmd, OSDP_COMPLETION_FLUSHED);
		cp_cmd_free(pd, cmd);
	}
	/* Whatever the band did not swallow keeps its place at the front. */
	while (queue_dequeue(&drain, &node) == 0) {
		queue_enqueue(&kept, node);
	}
	/* Then anything a completion submitted while we were draining. */
	while (queue_dequeue(&pd->cmd_queue, &node) == 0) {
		queue_enqueue(&kept, node);
	}
	pd->cmd_queue = kept;

	if (!stop_seen) {
		/* Ran to the end of the queue: the STOP was never submitted, so
		 * the tail is inside the band we just dropped. */
		pd->trs.band_open = false;
	}
}

/* Poll only as often as OSDP_PD_POLL_TIMEOUT_MS allows; -1 means "not yet" */
static int cp_get_poll_command(struct osdp_pd *pd)
{
	if (osdp_millis_since(pd->tstamp) > OSDP_PD_POLL_TIMEOUT_MS) {
		pd->tstamp = osdp_millis_now();
		return CMD_POLL;
	}

	return -1;
}

/*
 * Feature-engine contract: each engine below (file/piv/bio) is a polled
 * command source with private state. To participate here an engine exports:
 *
 *   *_is_active(pd)      cheap liveness predicate; false when idle
 *   *_abort(pd)          idempotent teardown; fires MP START-before-DONE;
 *                        must be wired into osdp_engines_abort()
 *   *_cp_get_command(pd) >0 wire cmd to send now, 0 not mine (ask next),
 *                        -1 mine but hold the bus this tick
 *   *_pd_reply_pending(pd)  (optional, PD role) continuation to drain on POLL
 *
 * Priority is positional: app queue first, then engines in order, then the
 * paced keep-alive POLL. Engines are consulted *before* the POLL timer so an
 * active transfer streams at full refresh rate.
 */
static int cp_get_online_command(struct osdp_pd *pd)
{
	const struct osdp_cmd *cmd;
	int ret;

	/* Leave the app's commands queued; they go out in the new session. */
	if (sc_is_missing(pd)) {
		make_request(pd, CP_REQ_RESTART_SC);
		return -1;
	}

	/*
	 * A PD sizes its replies by its own buffer until told ours; one with
	 * a larger buffer would otherwise send replies we have to drop. Sent
	 * once online, so it rides the secure channel when there is one.
	 */
	if (!ISSET_FLAG(pd, PD_FLAG_RX_SIZE_SENT)) {
		SET_FLAG(pd, PD_FLAG_RX_SIZE_SENT);
		return CMD_ACURXSIZE;
	}

	if (cp_cmd_dequeue(pd, &cmd) == 0) {
		if (cp_cmd_is_trs(cmd, OSDP_TRS_CMD_START)) {
			/* Open a TRS session; the transition runs through the
			 * usual request path, nothing goes on the wire now. */
			pd->trs.reader = cmd->trs.reader;
			pd->trs.session_cmd = cmd;
			pd->active_cmd = NULL;
			make_request(pd, CP_REQ_TRS_OPEN);
			return -1;
		}
		return cp_setup_active_cmd(pd, cmd);
	}

	ret = osdp_file_tx_get_command(pd);
	if (ret != 0) {
		return ret;
	}

	ret = osdp_piv_cp_get_command(pd);
	if (ret != 0) {
		return ret;
	}

	ret = osdp_bio_cp_get_command(pd);
	if (ret != 0) {
		return ret;
	}

	/* Sitting after the staged engines above pauses the presence scan for
	 * as long as any of them has work; a queued band parks it via
	 * trs.band_open, which is set at submit time. */
	if (osdp_trs_scan_probe_due(pd)) {
		make_request(pd, CP_REQ_TRS_SCAN);
		return -1;
	}

	return cp_get_poll_command(pd);
}

static void notify_trs_status(struct osdp_pd *pd,
			      enum osdp_trs_session_status_e status);

/*
 * Command selector for a TRS session (the band of commands between a START and
 * its STOP). Mode negotiation and teardown are library-generated straight from
 * pd->trs.state (active_cmd == NULL, which is how osdp_trs_cmd_build() knows to
 * serialize a session step instead of a card command); in XMIT the band's card
 * commands are drained in order, and CMD_POLL keeps the link warm between them.
 *
 * During an app band the queue can only hand us a card command or the STOP that
 * ends it; cp_band_admit() turned away anything else when it was submitted.
 * During a scan probe there is no band, so ordinary app commands may surface
 * too: they run inline (mode 01 only suppresses the reader's own card
 * processing) -- except a START, which is the app answering a sighting, and
 * turns the probe's transparent session into a band with no extra mode
 * negotiation on the wire.
 */
/*
 * Hold the band while a card command's answer is still to come. A STOP ends
 * the wait, as the app is abandoning the card; so does the PD staying silent
 * for OSDP_TRS_ANSWER_TOUT_MS -- except on a PIN entry, which waits on a
 * person typing.
 */
static bool cp_trs_answer_pending(struct osdp_pd *pd)
{
	const struct osdp_cmd *cmd = pd->trs.answer_cmd;
	queue_node_t *node;

	if (cmd == NULL) {
		return false;
	}
	if (queue_peek_first(&pd->cmd_queue, &node) == 0 &&
	    cp_cmd_is_trs(CONTAINER_OF(node, struct osdp_cmd, _node),
			  OSDP_TRS_CMD_STOP)) {
		cp_trs_settle_answer(pd, OSDP_COMPLETION_FLUSHED);
		return false;
	}
	if (cmd->trs.command != OSDP_TRS_CMD_ENTER_PIN &&
	    osdp_millis_since(pd->trs.answer_tstamp) >
		    OSDP_TRS_ANSWER_TOUT_MS) {
		LOG_WRN("TRS: card command unanswered; moving on");
		cp_trs_settle_answer(pd, OSDP_COMPLETION_FAILED);
		return false;
	}
	return true;
}

/*
 * An app session with nothing to send for OSDP_TRS_IDLE_TOUT_MS is one its app
 * has abandoned. Close it as a STOP would, and fail it, so that the reader goes
 * back to reporting ordinary card reads.
 */
static bool cp_trs_idle_expired(struct osdp_pd *pd)
{
	if (pd->trs.probe ||
	    osdp_millis_since(pd->trs.idle_tstamp) <= OSDP_TRS_IDLE_TOUT_MS) {
		return false;
	}
	LOG_WRN("TRS: session idle for %ums; closing it",
		(unsigned)OSDP_TRS_IDLE_TOUT_MS);
	osdp_trs_note_failure(pd, OSDP_TRS_FAIL_IDLE);
	return true;
}

static int cp_get_trs_command(struct osdp_pd *pd)
{
	const struct osdp_cmd *cmd;

	switch (pd->trs.state) {
	case TRS_STATE_XMIT:
		if (cp_trs_answer_pending(pd)) {
			pd->trs.idle_tstamp = osdp_millis_now();
			return cp_get_poll_command(pd);
		}
		if (cp_cmd_dequeue(pd, &cmd)) {
			if (cp_trs_idle_expired(pd)) {
				pd->active_cmd = NULL;
				pd->trs.state = TRS_STATE_DISCONNECT_CARD;
				return CMD_XWR;
			}
			if (pd->trs.probe && osdp_trs_probe_expired(pd)) {
				/* Probe is done: no card transaction to
				 * disconnect, just restore the default mode */
				pd->trs.state = TRS_STATE_TEARDOWN;
				return CMD_XWR;
			}
			if (osdp_trs_scan_ask_due(pd)) {
				/* The scan's own question: nobody queued it,
				 * so there is no app command behind it. */
				pd->active_cmd = NULL;
				osdp_trs_scan_note_ask(pd);
				return CMD_XWR;
			}
			return cp_get_poll_command(pd);
		}
		pd->trs.idle_tstamp = osdp_millis_now();
		if (pd->trs.probe && cp_cmd_is_trs(cmd, OSDP_TRS_CMD_START)) {
			/* Transparent mode is the whole PD's, so a probe of
			 * one reader serves a band for any of them. */
			pd->trs.reader = cmd->trs.reader;
			cp_discard_cmd(pd, cmd, OSDP_COMPLETION_OK);
			osdp_trs_probe_adopted(pd);
			LOG_INF("TRS session opened (adopted scan probe)");
			notify_trs_status(pd, OSDP_TRS_SESSION_OPENED);
			return cp_get_trs_command(pd);
		}
		if (cp_cmd_is_trs(cmd, OSDP_TRS_CMD_STOP)) {
			pd->trs.session_cmd = cmd;
			pd->active_cmd = NULL;
			pd->trs.stop_pending = false;
			pd->trs.state = TRS_STATE_DISCONNECT_CARD;
			return CMD_XWR;
		}
		return cp_setup_active_cmd(pd, cmd);
	case TRS_STATE_SET_MODE:
	case TRS_STATE_DISCONNECT_CARD:
	case TRS_STATE_TEARDOWN:
		pd->active_cmd = NULL;
		return CMD_XWR;
	default:
		return cp_get_poll_command(pd);
	}
}

static void notify_pd_status(struct osdp_pd *pd, bool is_online)
{
	struct osdp *ctx = pd_to_osdp(pd);
	struct osdp_event evt;

	if (!ctx->event_callback || !is_notifications_enabled(pd)) {
		return;
	}

	evt.type = OSDP_EVENT_NOTIFICATION;
	evt.notif.type = OSDP_NOTIFICATION_PD_STATUS;
	evt.notif.pd_status.online = is_online;
	ctx->event_callback(ctx->event_callback_arg, pd->idx, &evt);
	osdp_metrics_report(pd, OSDP_METRIC_EVENT);
}

static void notify_pd_id(struct osdp_pd *pd)
{
	struct osdp *ctx = pd_to_osdp(pd);
	struct osdp_event evt;

	if (!ctx->event_callback || !is_notifications_enabled(pd)) {
		return;
	}

	evt.type = OSDP_EVENT_NOTIFICATION;
	evt.notif.type = OSDP_NOTIFICATION_PD_ID;
	evt.notif.pd_id = pd->id;
	ctx->event_callback(ctx->event_callback_arg, pd->idx, &evt);
	osdp_metrics_report(pd, OSDP_METRIC_EVENT);
}

static void notify_trs_status(struct osdp_pd *pd,
			      enum osdp_trs_session_status_e status)
{
	struct osdp *ctx = pd_to_osdp(pd);
	struct osdp_event evt;

	if (!ctx->event_callback || !is_notifications_enabled(pd)) {
		return;
	}

	evt.type = OSDP_EVENT_NOTIFICATION;
	evt.notif.type = OSDP_NOTIFICATION_TRS_STATUS;
	evt.notif.trs_status.status = status;
	evt.notif.trs_status.reader =
		(status == OSDP_TRS_SCAN_SUSPENDED ||
		 status == OSDP_TRS_SCAN_NO_DEPARTURE) ?
			pd->trs.scan.reader : pd->trs.reader;
	if (status == OSDP_TRS_SESSION_FAILED) {
		evt.notif.trs_status.reason = pd->trs.fail_reason;
		evt.notif.trs_status.nak_code = pd->trs.fail_nak_code;
	} else {
		evt.notif.trs_status.reason = OSDP_TRS_FAIL_NONE;
		evt.notif.trs_status.nak_code = 0;
	}
	ctx->event_callback(ctx->event_callback_arg, pd->idx, &evt);
	osdp_metrics_report(pd, OSDP_METRIC_EVENT);
}

static void notify_sc_status(struct osdp_pd *pd)
{
	struct osdp *ctx = pd_to_osdp(pd);
	struct osdp_event evt;

	if (!ctx->event_callback || !is_notifications_enabled(pd)) {
		return;
	}

	evt.type = OSDP_EVENT_NOTIFICATION;
	evt.notif.type = OSDP_NOTIFICATION_SC_STATUS;
	evt.notif.sc_status.active = sc_is_active(pd);
	evt.notif.sc_status.scbk_d = sc_use_scbkd(pd);
	ctx->event_callback(ctx->event_callback_arg, pd->idx, &evt);
	osdp_metrics_report(pd, OSDP_METRIC_EVENT);
}

/*
 * A KEYSET on SCBK-D is the CP's own, carrying its main key, which the PD
 * commits directly. Any other was staged at submit and stays staged: both
 * sides keep their main keys and a new session tries the staged one.
 * Either way install mode has served its purpose (v2.2 section D.8).
 */
static void cp_keyset_complete(struct osdp_pd *pd)
{
	CLEAR_FLAG(pd, PD_FLAG_SC_USE_SCBKD);
	CLEAR_FLAG(pd, PD_FLAG_INSTALL_MODE);
	sc_deactivate(pd);
	notify_sc_status(pd);
	if (cp_is_online(pd)) {
		make_request(pd, CP_REQ_RESTART_SC);
		LOG_INF("KEYSET acknowledged; restarting SC on the staged SCBK");
	}
}

static bool cp_check_online_response(struct osdp_pd *pd)
{
	/* Always allow an ACK from the PD; Also, the most common case */
	if (pd->reply_id == REPLY_ACK) {
		if (pd->cmd_id == CMD_KEYSET) {
			/**
			 * When we received an ACK for keyset (either in current
			 * SC session or in plaintext after PD discarded the SC
			 * in favour of the new SCBK), we need to call to commit
			 * the new key pd->sc.scbk and restart the SC.
			 */
			cp_keyset_complete(pd);
		}
		return true;
	}

	/* A PD need not implement osdp_ACURXSIZE; one that declines it goes
	 * on sizing replies by its own buffer, which is how it began. Any
	 * code will do, unless it says the link itself is broken. */
	if (pd->cmd_id == CMD_ACURXSIZE && pd->reply_id == REPLY_NAK &&
	    pd->nak_code != OSDP_PD_NAK_SEQ_NUM &&
	    pd->nak_code != OSDP_PD_NAK_SC_UNSUP &&
	    pd->nak_code != OSDP_PD_NAK_SC_COND) {
		LOG_INF("PD declined osdp_ACURXSIZE (NAK %d)", pd->nak_code);
		return true;
	}

	/* Otherwise a NAK or no response is always an error */
	if (pd->reply_id == REPLY_NAK || pd->reply_id == REPLY_INVALID) {
		return false;
	}

	/* These two answer their command by saying it failed; see the
	 * soft-failure handling in state_update(). */
	if (pd->cmd_id == CMD_MFG && pd->reply_id == REPLY_MFGERRR) {
		return false;
	}
	if (pd->cmd_id == CMD_XWR && pd->reply_id == REPLY_XRD) {
		return !pd->trs.reply_error;
	}

	return cp_reply_answers_cmd(pd->cmd_id, pd->reply_id) ||
	       (pd->cmd_id == CMD_POLL && is_ignore_unsolicited_messages(pd));
}

static inline int state_get_cmd(struct osdp_pd *pd)
{
	enum osdp_cp_state_e state = pd->state;

	switch (state) {
	case OSDP_CP_STATE_INIT:
		return CMD_ID;
	case OSDP_CP_STATE_CAPDET:
		return CMD_CAP;
	case OSDP_CP_STATE_SC_CHLNG:
		return CMD_CHLNG;
	case OSDP_CP_STATE_SC_SCRYPT:
		return CMD_SCRYPT;
	case OSDP_CP_STATE_SET_SCBK:
		return CMD_KEYSET;
	case OSDP_CP_STATE_ONLINE:
		return cp_get_online_command(pd);
	case OSDP_CP_STATE_TRS_SETUP:
	case OSDP_CP_STATE_TRS_RUN:
		return cp_get_trs_command(pd);
	default:
		return -1;
	}
}

static inline bool state_check_reply(struct osdp_pd *pd)
{
	enum osdp_cp_state_e state = pd->state;

	switch (state) {
	case OSDP_CP_STATE_INIT:
		return pd->reply_id == REPLY_PDID;
	case OSDP_CP_STATE_CAPDET:
		return pd->reply_id == REPLY_PDCAP;
	case OSDP_CP_STATE_SC_CHLNG:
		return pd->reply_id == REPLY_CCRYPT;
	case OSDP_CP_STATE_SC_SCRYPT:
		return pd->reply_id == REPLY_RMAC_I;
	case OSDP_CP_STATE_SET_SCBK:
		return pd->reply_id == REPLY_ACK;
	case OSDP_CP_STATE_ONLINE:
		return cp_check_online_response(pd);
	case OSDP_CP_STATE_TRS_SETUP:
	case OSDP_CP_STATE_TRS_RUN:
		return cp_check_online_response(pd);
	default:
		return false;
	}
}

/*
 * The two transition tables below are pure functions of `pd`: guards and
 * next-state selection only, no writes, no logging. They may be evaluated
 * any number of times. Everything that must happen exactly once when a
 * transition is taken lives in cp_transition_effects(); state *entry*
 * actions live in cp_state_change().
 */
static enum osdp_cp_state_e get_next_ok_state(struct osdp_pd *pd)
{
	switch (pd->state) {
	case OSDP_CP_STATE_INIT:
		return OSDP_CP_STATE_CAPDET;
	case OSDP_CP_STATE_CAPDET:
		if (sc_is_capable(pd)) {
			return OSDP_CP_STATE_SC_CHLNG;
		}
		if (sc_is_required(pd)) {
			return OSDP_CP_STATE_OFFLINE;
		}
		return OSDP_CP_STATE_ONLINE;
	case OSDP_CP_STATE_SC_CHLNG:
		return OSDP_CP_STATE_SC_SCRYPT;
	case OSDP_CP_STATE_SC_SCRYPT:
		if (sc_use_scbkd(pd)) {
			return OSDP_CP_STATE_SET_SCBK;
		}
		return OSDP_CP_STATE_ONLINE;
	case OSDP_CP_STATE_SET_SCBK:
		return OSDP_CP_STATE_SC_CHLNG;
	case OSDP_CP_STATE_ONLINE:
		if (cp_sc_should_retry(pd)) {
			return OSDP_CP_STATE_SC_CHLNG;
		}
		return OSDP_CP_STATE_ONLINE;
	case OSDP_CP_STATE_OFFLINE:
		if (osdp_millis_since(pd->tstamp) > pd->wait_ms) {
			return OSDP_CP_STATE_INIT;
		}
		return OSDP_CP_STATE_OFFLINE;
	case OSDP_CP_STATE_DISABLED:
		return OSDP_CP_STATE_DISABLED;
	default:
		BUG();
	}
}

static enum osdp_cp_state_e get_next_err_state(struct osdp_pd *pd)
{
	switch (pd->state) {
	case OSDP_CP_STATE_INIT:
		return OSDP_CP_STATE_OFFLINE;
	case OSDP_CP_STATE_CAPDET:
		return OSDP_CP_STATE_OFFLINE;
	case OSDP_CP_STATE_SC_CHLNG:
		if (sc_is_required(pd)) {
			return OSDP_CP_STATE_OFFLINE;
		}
		if (is_install_mode(pd) && !sc_use_scbkd(pd) &&
		    !sc_was_established(pd)) {
			/* Self-transition: retry the handshake with SCBK-D */
			return OSDP_CP_STATE_SC_CHLNG;
		}
		return OSDP_CP_STATE_ONLINE;
	case OSDP_CP_STATE_SC_SCRYPT:
		if (sc_is_required(pd)) {
			return OSDP_CP_STATE_OFFLINE;
		}
		return OSDP_CP_STATE_ONLINE;
	case OSDP_CP_STATE_SET_SCBK:
		if (sc_is_required(pd) || sc_use_scbkd(pd)) {
			return OSDP_CP_STATE_OFFLINE;
		}
		return OSDP_CP_STATE_ONLINE;
	case OSDP_CP_STATE_ONLINE:
		return OSDP_CP_STATE_OFFLINE;
	case OSDP_CP_STATE_OFFLINE:
		return OSDP_CP_STATE_OFFLINE;
	case OSDP_CP_STATE_DISABLED:
		return OSDP_CP_STATE_DISABLED;
	default:
		BUG();
	}
}

static inline enum osdp_cp_state_e get_next_state(struct osdp_pd *pd, int err)
{
	return (err == 0) ? get_next_ok_state(pd) : get_next_err_state(pd);
}

/*
 * Transition effects: run exactly once per state_update() pass, after the
 * (pure) tables picked `next` and before cp_state_change() applies it. Keyed
 * on (cur, err, next) because several effects are transition-specific rather
 * than state-specific, and some ride self-transitions that never reach
 * cp_state_change() (the SC_CHLNG -> SC_CHLNG SCBK-D retry must NOT re-run
 * osdp_sc_setup(), so it must not be an entry action).
 *
 * PD_FLAG_SC_USE_SCBKD is a shadow sub-state of SC_CHLNG (which key the
 * next handshake attempt uses). Promoting it to explicit states is possible
 * but not worth the churn; this function is the only writer.
 */
static void cp_transition_effects(struct osdp_pd *pd, enum osdp_cp_state_e cur,
				  enum osdp_cp_state_e next, int err)
{
	if (err == 0) {
		switch (cur) {
		case OSDP_CP_STATE_CAPDET:
			if (next == OSDP_CP_STATE_SC_CHLNG) {
				CLEAR_FLAG(pd, PD_FLAG_SC_USE_SCBKD);
			} else if (next == OSDP_CP_STATE_OFFLINE) {
				LOG_ERR("SC disabled/incapable but required; "
					"Set PD offline");
			}
			break;
		case OSDP_CP_STATE_SC_SCRYPT:
			sc_activate(pd);
			notify_sc_status(pd);
			if (next == OSDP_CP_STATE_SET_SCBK) {
				LOG_WRN("SC active with SCBK-D. Set SCBK");
			} else {
				SET_FLAG(pd, PD_FLAG_SC_ESTABLISHED);
			}
			break;
		case OSDP_CP_STATE_SET_SCBK:
			cp_keyset_complete(pd);
			break;
		case OSDP_CP_STATE_ONLINE:
			if (next == OSDP_CP_STATE_SC_CHLNG) {
				LOG_INF("Attempting to restart SC after %d "
					"seconds",
					OSDP_PD_SC_RETRY_MS / 1000);
			}
			break;
		default:
			break;
		}
		return;
	}

	switch (cur) {
	case OSDP_CP_STATE_SC_CHLNG:
		if (next == OSDP_CP_STATE_OFFLINE) {
			LOG_ERR("CHLNG failed but SC is required; "
				"Set PD offline");
			if (sc_was_established(pd)) {
				LOG_EM("SC failed on a PD that was secured"
				       " before. Has this PD been swapped?");
			}
		} else if (next == OSDP_CP_STATE_SC_CHLNG) {
			SET_FLAG(pd, PD_FLAG_SC_USE_SCBKD);
			LOG_WRN("SC Failed. Retry with SCBK-D");
		} else {
			CLEAR_FLAG(pd, PD_FLAG_SC_USE_SCBKD);
			/**
			 * SC setup failed; Update sc_tstamp so the next retry
			 * happens after OSDP_PD_SC_RETRY_MS.
			 */
			pd->sc_tstamp = osdp_millis_now();
		}
		break;
	case OSDP_CP_STATE_SC_SCRYPT:
		if (next == OSDP_CP_STATE_OFFLINE) {
			LOG_ERR("SCRYPT failed but SC is required; "
				"Set PD offline");
		} else {
			/* The PD may hold the session the CP just refused.
			 * Starting over at sequence 0 makes it discard that
			 * session, so plaintext works; as for a failed CHLNG,
			 * the next attempt waits OSDP_PD_SC_RETRY_MS. */
			osdp_phy_state_reset(pd, true);
			pd->sc_tstamp = osdp_millis_now();
		}
		break;
	case OSDP_CP_STATE_SET_SCBK:
		sc_deactivate(pd);
		notify_sc_status(pd);
		if (next == OSDP_CP_STATE_OFFLINE) {
			LOG_ERR("Failed to set SCBK; Set PD offline");
		}
		break;
	default:
		break;
	}
}

/*
 * The link went down under an app's TRS session, or under a START still
 * waiting to open one. Nothing more of that session will reach the reader:
 * fail what waits on it, drop the rest of its band and tell the app.
 */
static void cp_trs_end_on_link_loss(struct osdp_pd *pd)
{
	const struct osdp_cmd *held = pd->trs.session_cmd;
	bool held_start = held && cp_cmd_is_trs(held, OSDP_TRS_CMD_START);
	bool running = ISSET_FLAG(pd, PD_FLAG_TRS_ACTIVE) && !pd->trs.probe;

	pd->request &= ~CP_REQ_TRS_OPEN;
	CLEAR_FLAG(pd, PD_FLAG_TRS_ACTIVE);
	if (held_start || running) {
		if (held_start) {
			/* Still holding what the previous session ended with */
			pd->trs.failed = false;
		}
		osdp_trs_note_failure(pd, OSDP_TRS_FAIL_LINK_DOWN);
		LOG_WRN("TRS session lost with the link");
		notify_trs_status(pd, OSDP_TRS_SESSION_FAILED);
	}
	cp_trs_settle_answer(pd, OSDP_COMPLETION_FAILED);
	cp_trs_settle_session(pd, OSDP_COMPLETION_FAILED);
	if (held_start || (running && pd->trs.stop_pending)) {
		cp_flush_trs_band(pd);
	}
}

static void cp_state_change(struct osdp_pd *pd, enum osdp_cp_state_e next)
{
	enum osdp_cp_state_e cur = pd->state;
	/*
	 * Report the online/offline transition, not entry into a particular
	 * state. A PD leaving ONLINE for a secure channel re-handshake stops
	 * accepting commands exactly as one going OFFLINE does, so the
	 * application has to hear about it; keying the notification off
	 * cp_is_online() is what keeps the reports and osdp_get_status_mask()
	 * telling the same story -- including across a TRS session, which the
	 * PD serves without ever leaving online.
	 */
	bool was_online = cp_state_is_online(cur);
	bool now_online = cp_state_is_online(next);

	switch (next) {
	case OSDP_CP_STATE_INIT:
		osdp_phy_state_reset(pd, true);
		osdp_trs_probe_reset(pd);
		/* The PD on the other end may have restarted, or been swapped */
		CLEAR_FLAG(pd, PD_FLAG_RX_SIZE_SENT);
		break;
	case OSDP_CP_STATE_ONLINE:
		CLEAR_FLAG(pd, PD_FLAG_TRS_ACTIVE);
		/* End of a TRS session: the PD never left online, so what the
		 * app is told here is the session outcome. */
		if (cur == OSDP_CP_STATE_TRS_SETUP ||
		    cur == OSDP_CP_STATE_TRS_RUN) {
			cp_trs_settle_answer(pd, OSDP_COMPLETION_FLUSHED);
			if (pd->trs.probe) {
				/* A probe has no band to flush and no session
				 * to report; a refusal only advances the retry
				 * backoff and tells the app the scan stalled. */
				if (osdp_trs_probe_close(pd)) {
					LOG_WRN("TRS: scan probe refused; backing off");
					notify_trs_status(pd, OSDP_TRS_SCAN_SUSPENDED);
				}
				break;
			}
			LOG_INF("TRS session %s",
				pd->trs.failed ? "failed" : "closed");
			/* The outcome goes out before the commands it settles,
			 * as a card's answer does before its command. */
			notify_trs_status(pd, pd->trs.failed ?
						      OSDP_TRS_SESSION_FAILED :
						      OSDP_TRS_SESSION_CLOSED);
			cp_trs_settle_session(pd, pd->trs.failed ?
						      OSDP_COMPLETION_FAILED :
						      OSDP_COMPLETION_OK);
			if (pd->trs.stop_pending) {
				cp_flush_trs_band(pd);
			}
			break;
		}
		LOG_INF("Online; %s SC", sc_is_active(pd) ? "With" : "Without");
		break;
	case OSDP_CP_STATE_OFFLINE:
		pd->tstamp = osdp_millis_now();
		pd->wait_ms = OSDP_ONLINE_RETRY_WAIT_MAX_MS;
		/* Session-scoped requests refer to a session that no longer
		 * exists; a stale one must not fire on the next ONLINE visit.
		 * Lifecycle bits (DISABLE/ENABLE) survive. */
		pd->request &= ~(CP_REQ_RESTART_SC | CP_REQ_OFFLINE);
		sc_deactivate(pd);
		notify_sc_status(pd);
		LOG_ERR("Going offline for %" PRIu32
			" seconds; Was in '%s' state",
			pd->wait_ms / 1000, state_get_name(cur));
		osdp_engines_abort(pd);
		cp_trs_end_on_link_loss(pd);
		break;
	case OSDP_CP_STATE_SC_CHLNG:
		/* A restart can arrive with the old session still up (a
		 * MAC-verified NAK, a plaintext reply); the phy would frame
		 * the CHLNG as a secure message of that session. */
		if (sc_is_active(pd)) {
			sc_deactivate(pd);
			notify_sc_status(pd);
		}
		osdp_phy_state_reset(pd, true);
		osdp_sc_setup(pd);
		break;
	case OSDP_CP_STATE_DISABLED:
		pd->request &= ~(CP_REQ_RESTART_SC | CP_REQ_OFFLINE);
		sc_deactivate(pd);
		notify_sc_status(pd);
		osdp_engines_abort(pd);
		cp_trs_end_on_link_loss(pd);
		osdp_phy_state_reset(pd, true);
		LOG_INF("PD disabled; going offline until re-enabled");
		break;
	case OSDP_CP_STATE_TRS_SETUP:
		pd->trs.state = TRS_STATE_SET_MODE;
		pd->trs.mode = TRS_MODE_00; /* until the PD accepts mode 01 */
		pd->trs.failed = false;
		pd->trs.fail_reason = OSDP_TRS_FAIL_NONE;
		pd->trs.stop_pending = true;
		SET_FLAG(pd, PD_FLAG_TRS_ACTIVE);
		break;
	case OSDP_CP_STATE_TRS_RUN:
		/* A refused mode-set also passes through here, on its way to
		 * restoring the reader; that session never opened. */
		if (cur == OSDP_CP_STATE_TRS_SETUP && !pd->trs.failed) {
			if (pd->trs.probe) {
				/* Dwell starts when mode 01 is confirmed, not
				 * when the probe was scheduled */
				LOG_DBG("TRS: scan probe in transparent mode");
				osdp_trs_probe_note_run(pd);
				break;
			}
			LOG_INF("TRS session opened");
			pd->trs.idle_tstamp = osdp_millis_now();
			cp_trs_settle_session(pd, OSDP_COMPLETION_OK);
			notify_trs_status(pd, OSDP_TRS_SESSION_OPENED);
		}
		break;
	default:
		break;
	}

	LOG_DBG("StateChange: [%s] -> [%s] (SC-%s%s)", state_get_name(cur),
		state_get_name(next), sc_is_active(pd) ? "Active" : "Inactive",
		(sc_is_active(pd) && sc_use_scbkd(pd)) ? " with SCBK-D" : "");

	pd->state = next;

	/* After pd->state, so that a handler which calls back into libosdp --
	 * osdp_get_status_mask(), say -- sees what the notification reports. */
	if (was_online != now_online) {
		notify_pd_status(pd, now_online);
	}
}

/*
 * CMD_XWR carries two kinds of traffic: the mode-set, card-terminate and
 * mode-restore exchanges the library sequences on its own, and the card
 * commands the app queued into the session's band. Only the latter are drained
 * in TRS_STATE_XMIT, and only they are the app's to fail: if the PD refuses to
 * enter or leave transparent mode, the session cannot run at all.
 */
static bool cp_trs_cmd_is_app_owned(struct osdp_pd *pd)
{
	/*
	 * The presence scan's card scan runs in TRS_STATE_XMIT too, but it is
	 * the library's own question -- nobody queued it and nobody is waiting
	 * on it, and a reader refusing it must reach the error path that latches
	 * that fact rather than being written off as one failed app command.
	 */
	return pd->trs.state == TRS_STATE_XMIT && !pd->trs.scan.asking;
}

static bool cp_cmd_is_app_owned(struct osdp_pd *pd)
{
	switch (pd->cmd_id) {
	case CMD_XWR:
		return cp_trs_cmd_is_app_owned(pd);
	case CMD_OUT:
	case CMD_LED:
	case CMD_BUZ:
	case CMD_TEXT:
	case CMD_TDSET:
	case CMD_ISTAT:
	case CMD_OSTAT:
	case CMD_LSTAT:
	case CMD_RSTAT:
	case CMD_COMSET:
	case CMD_KEYSET:
	case CMD_MFG:
	case CMD_BIOREAD:
	case CMD_BIOMATCH:
	case CMD_PIVDATA:
	case CMD_GENAUTH:
	case CMD_CRAUTH:
	case CMD_FILETRANSFER:
		return true;
	default:
		/* CMD_POLL, CMD_ID, CMD_CAP, CMD_CHLNG and CMD_SCRYPT are ours;
		 * if the PD refuses them, the link is not usable. */
		return false;
	}
}

static bool cp_nak_code_is_app_level(uint8_t nak_code)
{
	switch (nak_code) {
	case OSDP_PD_NAK_CMD_LEN:
	case OSDP_PD_NAK_CMD_UNKNOWN:
	case OSDP_PD_NAK_BIO_TYPE:
	case OSDP_PD_NAK_BIO_FMT:
	case OSDP_PD_NAK_RECORD:
		return true;
	default:
		/* MSG_CHK, SEQ_NUM, SC_UNSUP and SC_COND describe the state of
		 * the link rather than the command; they need the state machine
		 * to reset the connection. */
		return false;
	}
}

/**
 * A command can fail without the link being at fault: the PD received the frame
 * and declined to act on it. Such failures are reported to the app and the PD
 * stays online -- and, inside a TRS session, the card session stays open, so a
 * refused APDU costs the app that one transaction and no more.
 *
 * This can only happen for a command the app asked for, and only
 * when the PD answered us; a timeout or a malformed reply is always a hard
 * failure, as is an unexpected (if well formed) reply, which means the PD has
 * lost track of the exchange. A command that never went out is as good as
 * declined: it says nothing about the link.
 */
static bool cp_cmd_failure_is_soft(struct osdp_pd *pd)
{
	if (!cp_is_online(pd) || !cp_cmd_is_app_owned(pd)) {
		return false;
	}
	if (pd->phy_state == OSDP_CP_PHY_STATE_UNSENT) {
		return true;
	}
	if (pd->phy_state != OSDP_CP_PHY_STATE_DONE) {
		return false;
	}

	/* The vendor command failed, but the PD told us so in a reply of its
	 * own instead of a NAK. */
	if (pd->cmd_id == CMD_MFG && pd->reply_id == REPLY_MFGERRR) {
		return true;
	}

	/* The PD answered every retry with BUSY until the budget ran out:
	 * it is alive and coherent, just overloaded. Drop the command, not
	 * the link. */
	if (pd->reply_id == REPLY_BUSY) {
		return true;
	}

	/* Likewise for a card command the reader answered with an error report:
	 * that transaction failed, but the card session is still up. */
	if (pd->cmd_id == CMD_XWR && pd->reply_id == REPLY_XRD &&
	    pd->trs.reply_error) {
		return true;
	}

	/* A reader may NAK a card command it does not implement with any code
	 * it fancies -- the RPK40 answers CARD_SCAN with MSG_CHK. The command
	 * was delivered and answered; unless the code says the link itself is
	 * broken, the failure belongs to this one transaction. */
	if (pd->cmd_id == CMD_XWR && pd->reply_id == REPLY_NAK &&
	    pd->nak_code != OSDP_PD_NAK_SEQ_NUM &&
	    pd->nak_code != OSDP_PD_NAK_SC_UNSUP &&
	    pd->nak_code != OSDP_PD_NAK_SC_COND) {
		return true;
	}

	return pd->reply_id == REPLY_NAK &&
	       cp_nak_code_is_app_level(pd->nak_code);
}

/*
 * A PD that ACKs a card command is still working on it, and sends the answer
 * on a later poll. So is one that replies with a report it queued earlier,
 * such as a card it announced when the session opened. Keep the command
 * until the answer arrives instead of completing it now.
 */
static bool cp_trs_park_answer(struct osdp_pd *pd)
{
	if (pd->cmd_id != CMD_XWR || pd->active_cmd == NULL ||
	    !cp_trs_cmd_is_app_owned(pd)) {
		return false;
	}
	if (pd->reply_id != REPLY_ACK &&
	    !(pd->reply_id == REPLY_XRD && pd->trs.reply_unanswered)) {
		return false;
	}
	pd->trs.answer_cmd = pd->active_cmd;
	pd->trs.answer_tstamp = osdp_millis_now();
	return true;
}

static void state_update(struct osdp_pd *pd)
{
	int err;
	bool status;
	enum osdp_cp_state_e next, cur = pd->state;
	bool trs_probe_open = false;

	if (cp_phy_running(pd)) {
		err = cp_phy_state_update(pd);
		if (err == OSDP_CP_ERR_INPROG || err == OSDP_CP_ERR_DEFER) {
			return;
		}
	}

	err = OSDP_CP_ERR_NONE;
	switch (pd->phy_state) {
	case OSDP_CP_PHY_STATE_IDLE:
		pd->cmd_id = state_get_cmd(pd);
		if (pd->cmd_id > 0 && cp_phy_kick(pd)) {
			return;
		}
		break;
	case OSDP_CP_PHY_STATE_ERR:
	case OSDP_CP_PHY_STATE_UNSENT:
		err = OSDP_CP_ERR_GENERIC;
		__fallthrough;
	case OSDP_CP_PHY_STATE_DONE:
		status = state_check_reply(pd);
		if (status && pd->active_cmd && !pd->engine_cmd &&
		    osdp_bio_owns_cmd(pd, pd->cmd_id)) {
			/*
			 * A multipart BIOREADR is still reassembling across
			 * polls. Hand the command to the engine, which
			 * completes it at MP_DONE, and free the phy layer for
			 * the polls that pull the remaining fragments. A
			 * failed reply needs none of this: there is no
			 * reassembly left to wait for.
			 *
			 * The slot is taken only when it is free. Unlike file
			 * and PIV, nothing stops a BIOREAD from being queued
			 * mid file transfer, and displacing that transfer's
			 * command would strand it; such a reply settles here,
			 * as it did before.
			 */
			cp_own_engine_cmd(pd, pd->active_cmd,
					  OSDP_MP_MSG_BIOREAD);
		} else if (status && cp_trs_park_answer(pd)) {
			/* Completes when its answer arrives on a poll */
		} else {
			if (status && pd->active_cmd && pd->engine_cmd &&
			    osdp_bio_owns_cmd(pd, pd->cmd_id)) {
				/* The only notice an app gets that the
				 * reassembly guarantee lapsed for this one. */
				LOG_WRN("BIOREAD completes at first fragment; "
					"another engine holds this PD");
			}
			cp_complete_cmd(pd, pd->active_cmd,
					status ? OSDP_COMPLETION_OK :
						 OSDP_COMPLETION_FAILED);
		}
		pd->active_cmd = NULL;
		if (!status) {
			err = cp_cmd_failure_is_soft(pd) ? OSDP_CP_ERR_NONE :
							   OSDP_CP_ERR_GENERIC;
			if (err == OSDP_CP_ERR_NONE &&
			    pd->cmd_id == CMD_FILETRANSFER) {
				/* Going offline used to do this for us. */
				osdp_file_tx_abort(pd);
			}
			if (err == OSDP_CP_ERR_NONE &&
			    osdp_piv_owns_cmd(pd, pd->cmd_id)) {
				/* PD refused the smartcard command (NAK). */
				osdp_piv_abort(pd);
			}
		}
		osdp_phy_state_reset(pd, false);
		break;
	default:
		BUG();
	}

	if (check_request(pd, CP_REQ_LINK_RESET)) {
		/* Link integrity trumps whatever the transition tables would
		 * pick (and any pending session-scoped request): reconnect
		 * from scratch via the OFFLINE dwell. */
		next = OSDP_CP_STATE_OFFLINE;
	} else if (cur == OSDP_CP_STATE_TRS_SETUP ||
		   cur == OSDP_CP_STATE_TRS_RUN) {
		/* TRS runs a nested sub-FSM; advancing it mutates pd->trs, so it
		 * stays out of the pure protocol tables and runs here, once per
		 * pass, right where the next protocol state is decided. */
		next = (err == OSDP_CP_ERR_NONE) ? osdp_trs_state_update(pd)
						 : osdp_trs_state_update_err(pd);
		if (osdp_trs_scan_declined(pd)) {
			notify_trs_status(pd, OSDP_TRS_SCAN_NO_DEPARTURE);
		}
	} else {
		next = get_next_state(pd, err);
		cp_transition_effects(pd, cur, next, err);

		if (pd->state == OSDP_CP_STATE_ONLINE ||
		    next == OSDP_CP_STATE_ONLINE) {
			if (check_request(pd, CP_REQ_RESTART_SC)) {
				osdp_phy_state_reset(pd, true);
				next = OSDP_CP_STATE_SC_CHLNG;
			}
			if (check_request(pd, CP_REQ_OFFLINE)) {
				LOG_INF("Going offline due to request");
				next = OSDP_CP_STATE_OFFLINE;
			}
			/* A START was dequeued, or a presence probe fell due:
			 * open a TRS session. SCAN also carries the probe flag
			 * so the entry bookkeeping below can strip the app-band
			 * state that TRS_SETUP sets up by default. */
			if (check_request(pd, CP_REQ_TRS_OPEN)) {
				next = OSDP_CP_STATE_TRS_SETUP;
			}
			if (check_request(pd, CP_REQ_TRS_SCAN)) {
				next = OSDP_CP_STATE_TRS_SETUP;
				trs_probe_open = true;
			}
		}
	}

	/* DISABLE/ENABLE are checked last, unconditionally: the app's
	 * lifecycle verdict overrides any protocol-derived transition.
	 * The two bits cannot be pending together -- osdp_cp_enable_pd()
	 * refuses unless already DISABLED and disable refuses while a
	 * disable is pending -- so their textual order here never has to
	 * arbitrate a race. */
	if (check_request(pd, CP_REQ_DISABLE)) {
		next = OSDP_CP_STATE_DISABLED;
	}

	if (check_request(pd, CP_REQ_ENABLE)) {
		next = OSDP_CP_STATE_INIT;
	}

	if (cur != next) {
		cp_state_change(pd, next);
	}
	if (trs_probe_open && next == OSDP_CP_STATE_TRS_SETUP) {
		/* A probe undoes the app-band bookkeeping the TRS_SETUP entry
		 * just set up: no band to flush, no session notifications. */
		osdp_trs_probe_note_open(pd);
	}
}

/*
 * Decide whether a command may join the queue, and move the band with it. The
 * band boundary is a position in the queue, so it is decided here -- at the tail
 * the command is about to be appended to -- and never at dequeue: by the time a
 * command is dequeued, the app has long since been told it was accepted.
 */
static int cp_band_admit(struct osdp_pd *pd, const struct osdp_cmd *cmd)
{
	if (cp_cmd_is_trs(cmd, OSDP_TRS_CMD_START)) {
		if (pd->trs.band_open) {
			LOG_ERR("A TRS session is already open; STOP it first");
			return -1;
		}
		pd->trs.band_open = true;
		pd->trs.band_reader = cmd->trs.reader;
		return 0;
	}
	if (cp_cmd_is_trs(cmd, OSDP_TRS_CMD_STOP) && !pd->trs.band_open) {
		LOG_ERR("TRS stop without a session to close");
		return -1;
	}
	if (cmd->id == OSDP_CMD_XWR && !pd->trs.band_open) {
		LOG_ERR("TRS command outside a session; queue a START first");
		return -1;
	}
	if (cmd->id == OSDP_CMD_XWR && cmd->trs.reader != pd->trs.band_reader) {
		LOG_ERR("TRS command for reader %d inside a session with "
			"reader %d", cmd->trs.reader, pd->trs.band_reader);
		return -1;
	}
	if (cp_cmd_is_trs(cmd, OSDP_TRS_CMD_STOP)) {
		pd->trs.band_open = false;
		return 0;
	}
	/*
	 * Both carriers of a C-APDU are checked here so an oversized one, or a
	 * PIN layout the wire cannot carry, is turned away while the app can
	 * still act on it; the frame builder would otherwise catch it only
	 * once the band is already running.
	 */
	if (cp_cmd_is_trs(cmd, OSDP_TRS_CMD_SEND_APDU) ||
	    cp_cmd_is_trs(cmd, OSDP_TRS_CMD_ENTER_PIN)) {
		bool is_pin = cmd->trs.command == OSDP_TRS_CMD_ENTER_PIN;
		int apdu_len = is_pin ? cmd->trs.pin_entry.apdu.length :
					cmd->trs.apdu.length;
		int capacity = osdp_trs_apdu_capacity(pd, cmd->trs.command);

		if (apdu_len > capacity) {
			LOG_ERR("C-APDU of %d bytes cannot fit the %d-byte "
				"packet (max %d for this command)",
				apdu_len, get_tx_buf_size(pd), capacity);
			return -1;
		}
		if (is_pin &&
		    osdp_trs_pin_entry_check(pd, &cmd->trs.pin_entry)) {
			return -1;
		}
	}
	if (cmd->id != OSDP_CMD_XWR && pd->trs.band_open) {
		/*
		 * Sending it would interrupt the card transaction; queuing it
		 * would stall the APDUs behind it. Neither is ours to choose.
		 */
		LOG_ERR("Cannot queue %s inside a TRS session",
			osdp_cmd_name(cp_translate_cmd(pd, cmd)));
		return -1;
	}
	return 0;
}

/* Each length field must fit the array it describes: the command builder
 * copies that many bytes out of it. */
static bool cp_cmd_lengths_fit(const struct osdp_cmd *cmd)
{
	switch (cmd->id) {
	case OSDP_CMD_TEXT:
		return cmd->text.length <= OSDP_CMD_TEXT_MAX_LEN;
	case OSDP_CMD_MFG:
		return cmd->mfg.length <= OSDP_CMD_MFG_MAX_DATALEN;
	case OSDP_CMD_BIOMATCH:
		return cmd->biomatch.length <=
		       OSDP_CMD_BIOMATCH_MAX_TEMPLATE_LEN;
	default:
		return true;
	}
}

static int cp_submit_command(struct osdp_pd *pd, const struct osdp_cmd *cmd)
{
	int ret;
	const uint32_t all_flags = (
		OSDP_CMD_FLAG_BROADCAST
	);

	if (!pd_to_osdp(pd)->command_completion_callback) {
		LOG_ERR("Refusing command: no completion callback registered;"
			" it is how command ownership returns to the app");
		return -1;
	}

	if (pd->state == OSDP_CP_STATE_DISABLED) {
		LOG_ERR("PD is disabled");
		return -1;
	}

	if (!cp_is_online(pd)) {
		LOG_ERR("PD is not online");
		return -1;
	}

	if (cmd->flags & ~all_flags) {
		LOG_ERR("Invalid command flag");
		return -1;
	}

	if (!cp_cmd_lengths_fit(cmd)) {
		LOG_ERR("Command %d: data length exceeds its buffer", cmd->id);
		return -1;
	}

	if (cmd->flags & OSDP_CMD_FLAG_BROADCAST) {
		if (NUM_PD(pd->osdp_ctx) != 1) {
			LOG_ERR("Command broadcast is allowed only in single"
				" PD environments");
			return -1;
		}
		if (is_enforce_secure(pd)) {
			LOG_ERR("Cannot send command in broadcast mode"
				" due to ENFORCE_SECURE");
			return -1;
		}
	}

	int reader_no = osdp_cmd_reader_no(cmd);
	if (reader_no > pd->cap[OSDP_PD_CAP_READERS].num_items) {
		LOG_ERR("Command targets reader %d but PD advertises only %d",
			reader_no, pd->cap[OSDP_PD_CAP_READERS].num_items);
		return -1;
	}

	if (cmd->id == OSDP_CMD_FILE_TX) {
		ret = osdp_file_tx_command(pd, cmd->file_tx.id,
					   cmd->file_tx.flags);
		if (ret == 0) {
			/* The engine owns it now; it completes at MP_DONE. */
			cp_own_engine_cmd(pd, cmd, OSDP_MP_MSG_FILE_TRANSFER);
		}
		return ret;
	} else if (cmd->id == OSDP_CMD_PIVDATA ||
		   cmd->id == OSDP_CMD_GENAUTH ||
		   cmd->id == OSDP_CMD_CRAUTH) {
		/* Multi-exchange op driven from the refresh loop (like
		 * FILE_TX); it does not ride the command queue. */
		ret = osdp_piv_cp_submit(pd, cmd);
		if (ret == 0) {
			cp_own_engine_cmd(pd, cmd, cp_cmd_mp_type(cmd->id));
		}
		return ret;
	} else if (cmd->id == OSDP_CMD_KEYSET &&
		   (cmd->keyset.type != 1 || !sc_is_active(pd) ||
		    sc_use_scbkd(pd) ||
		    !osdp_scbk_is_usable(cmd->keyset.data))) {
		LOG_ERR("Invalid keyset request");
		return -1;
	} else if (cmd->id == OSDP_CMD_KEYSET &&
		   (ISSET_FLAG(pd, PD_FLAG_SCBK_STAGED) ||
		    ISSET_FLAG(pd, PD_FLAG_KEYSET_PENDING))) {
		LOG_ERR("A staged SCBK is not settled yet; refusing KEYSET");
		return -1;
	}

	if (cmd->id == OSDP_CMD_XWR) {
		if (!trs_capable(pd)) {
			LOG_ERR("PD has no smart-card support; dropping XWR");
			return -1;
		}
	}

	if (cp_band_admit(pd, cmd)) {
		return -1;
	}

	/* Staged before it is queued, so the CP holds every key the PD may
	 * come to hold from the moment the KEYSET can reach the wire. */
	if (cmd->id == OSDP_CMD_KEYSET) {
		osdp_stage_scbk(pd, cmd->keyset.data);
		SET_FLAG(pd, PD_FLAG_KEYSET_PENDING);
	}

	return cp_cmd_enqueue(pd, cmd);
}

static void cp_collect_init_flags(struct osdp_pd *pd, uint32_t flags)
{
	if (flags & OSDP_FLAG_ENFORCE_SECURE) {
		SET_FLAG(pd, PD_FLAG_ENFORCE_SECURE);
	}
	if (flags & OSDP_FLAG_INSTALL_MODE) {
		SET_FLAG(pd, PD_FLAG_INSTALL_MODE);
	}
	if (flags & OSDP_FLAG_IGN_UNSOLICITED) {
		SET_FLAG(pd, PD_FLAG_IGNORE_USR);
	}
	if (flags & OSDP_FLAG_ENABLE_NOTIFICATION) {
		SET_FLAG(pd, PD_FLAG_ENABLE_NOTIF);
	}
	if (flags & OSDP_FLAG_CAPTURE_PACKETS) {
		SET_FLAG(pd, PD_FLAG_CAPTURE_PKT);
	}
	if (flags & OSDP_FLAG_ALLOW_EMPTY_ENCRYPTED_DATA_BLOCK) {
		SET_FLAG(pd, PD_FLAG_ALLOW_EMPTY_EDB);
	}
	if (flags & OSDP_FLAG_BIOREADR_MULTIPART) {
		SET_FLAG(pd, PD_FLAG_BIOREADR_MP);
	}
}

static int cp_expand_pd_array(struct osdp *ctx, int num_pd,
			      struct osdp_pd **old_pd_array,
			      struct osdp_pd **new_pd_array, int *old_num_pd)
{
	*old_num_pd = ctx->_num_pd;
	*old_pd_array = ctx->pd;
	*new_pd_array = cp_pd_array_alloc(*old_num_pd, num_pd);
	if (*new_pd_array == NULL) {
		LOG_PRINT("Failed to allocate new osdp_pd[] context");
		return -1;
	}

	ctx->pd = *new_pd_array;
	ctx->_num_pd = *old_num_pd + num_pd;
#ifndef OPT_OSDP_STATIC
	if (*old_num_pd > 0) {
		memcpy(*new_pd_array, *old_pd_array,
		       sizeof(struct osdp_pd) * *old_num_pd);
	}
#endif /* OPT_OSDP_STATIC */
	return 0;
}

static int cp_setup_pd_rx_storage(struct osdp *ctx, struct osdp_pd *pd, int pd_idx)
{
#ifdef OPT_OSDP_RX_ZERO_COPY
	if (!ctx->channel.recv_pkt || !ctx->channel.release_pkt) {
		LOG_ERR("recv_pkt/release_pkt cannot be NULL in OPT_OSDP_RX_ZERO_COPY");
		return -1;
	}

	pd->rx_pkt = cp_rx_pkt_alloc(pd_idx);
	if (!pd->rx_pkt) {
		LOG_ERR("Failed to allocate rx_pkt");
		return -1;
	}

#else /* OPT_OSDP_RX_ZERO_COPY */
	ARG_UNUSED(ctx);

	pd->rx_rb = cp_rx_rb_alloc(pd_idx);
	if (!pd->rx_rb) {
		LOG_ERR("Failed to allocate rx_rb");
		return -1;
	}

#endif /* OPT_OSDP_RX_ZERO_COPY */
	return 0;
}

/*
 * Undo cp_setup_pd_rx_storage() and the capture context for PDs that were
 * already built when a later one failed. The static pools are owned by their
 * allocators, so this is a no-op there; the caller memsets those slots.
 */
static void cp_release_pd_resources(struct osdp_pd *pd_array, int count)
{
	struct osdp_pd *pd;
	int i;

	for (i = 0; i < count; i++) {
		pd = pd_array + i;
		if (is_capture_enabled(pd)) {
			osdp_packet_capture_finish(pd);
		}
#ifndef OPT_OSDP_STATIC
#ifdef OPT_OSDP_RX_ZERO_COPY
		osdp_free(pd->rx_pkt);
#else
		osdp_free(pd->rx_rb);
#endif
#endif /* OPT_OSDP_STATIC */
	}
}

static int cp_add_pd(struct osdp *ctx, int num_pd, const osdp_pd_info_t *info_list)
{
	int i, old_num_pd;
	struct osdp_pd *old_pd_array, *new_pd_array, *pd;
	const osdp_pd_info_t *info;
	const uint8_t *scbk;

	assert(num_pd);
	assert(info_list);

	if (cp_expand_pd_array(ctx, num_pd, &old_pd_array,
			       &new_pd_array, &old_num_pd)) {
		return -1;
	}

	for (i = 0; i < num_pd; i++) {
		info = info_list + i;
		pd = osdp_to_pd(ctx, i + old_num_pd);
		pd->idx = i + old_num_pd;
		pd->osdp_ctx = ctx;
		pd->packet_buf = osdp_tx_staging_buf(pd);
		if (info->name) {
			snprintf(pd->name, OSDP_PD_NAME_MAXLEN, "%s", info->name);
		} else {
			snprintf(pd->name, OSDP_PD_NAME_MAXLEN, "PD-%d", info->address);
		}
		pd->baud_rate = info->baud_rate;
		pd->address = info->address;
		pd->flags = 0;
		pd->seq_number = -1;
		cp_collect_init_flags(pd, info->flags);
		if (init_flags_conflict(info->flags)) {
			LOG_PRINT("ENFORCE_SECURE and INSTALL_MODE are"
				  " mutually exclusive");
			goto error;
		}
		SET_FLAG(pd, PD_FLAG_SC_DISABLED);
		/* Default to CRC-16 until we know PD capabilities */
		SET_FLAG(pd, PD_FLAG_CP_USE_CRC);
		if (cp_setup_pd_rx_storage(ctx, pd, i + old_num_pd)) {
			goto error;
		}
		scbk = info->scbk;
		if (scbk != NULL && !osdp_scbk_is_usable(scbk)) {
			LOG_ERR("SCBK is SCBK-D or all zeros; ignoring it");
			scbk = NULL;
		}
		if (scbk != NULL) {
			memcpy(pd->sc.scbk, scbk, 16);
			CLEAR_FLAG(pd, PD_FLAG_SC_DISABLED);
		} else if (is_enforce_secure(pd)) {
			LOG_PRINT("SCBK must be passed for each PD when"
				  " ENFORCE_SECURE is requested.");
			goto error;
		} else {
			LOG_WRN("SCBK not provided; secure channel is"
				" disabled. This PD will be polled in plain"
				" text");
		}
		if (cp_cmd_queue_init(pd)) {
			goto error;
		}
		if (IS_ENABLED(OPT_OSDP_SKIP_MARK_BYTE)) {
			SET_FLAG(pd, PD_FLAG_PKT_SKIP_MARK);
		}

		if (is_capture_enabled(pd)) {
			osdp_packet_capture_init(pd);
		}
	}
	SET_CURRENT_PD(ctx, 0);
	for (i = 0; i < old_num_pd; i++) {
		osdp_engines_rebind(osdp_to_pd(ctx, i));
	}

#ifndef OPT_OSDP_STATIC
	if (old_num_pd) {
		/* The copy handed to the new array carries the SCBKs and live
		 * session keys of every PD already registered. */
		osdp_fill_zeros(old_pd_array,
				sizeof(struct osdp_pd) * old_num_pd);
		osdp_free(old_pd_array);
	}
#endif
	return 0;

error:
	/* `i` is the PD that failed; it may be half-built, so it is included
	 * in the release sweep along with every PD before it. */
	cp_release_pd_resources(new_pd_array + old_num_pd, i + 1);
	ctx->pd = old_pd_array;
	ctx->_num_pd = old_num_pd;

#ifndef OPT_OSDP_STATIC
	osdp_fill_zeros(new_pd_array,
			sizeof(struct osdp_pd) * (old_num_pd + num_pd));
	osdp_free(new_pd_array);
#else
	memset(new_pd_array + old_num_pd, 0, sizeof(struct osdp_pd) * num_pd);
#endif
	return -1;
}

/* --- Exported Methods --- */

osdp_t *osdp_cp_setup(const struct osdp_channel *channel, int num_pd,
		      const osdp_pd_info_t *info)
{
	assert(channel);

	struct osdp *ctx = cp_ctx_alloc();
	if (ctx == NULL) {
		LOG_PRINT("Failed to allocate osdp context");
		return NULL;
	}

	input_check_init(ctx);
	osdp_crypt_setup();

#ifndef OPT_OSDP_LOG_MINIMAL
	logger_get_default(&ctx->logger);
#endif
	memcpy(&ctx->channel, channel, sizeof(ctx->channel));

	if (num_pd && cp_add_pd(ctx, num_pd, info)) {
		LOG_PRINT("Failed to add PDs");
		goto error;
	}

	LOG_PRINT("CP Setup complete; LibOSDP-%s %s NumPDs:%d",
		  osdp_get_version(), osdp_get_source_info(), NUM_PD(ctx));
	return ctx;
error:
	osdp_cp_teardown((osdp_t *)ctx);
	return NULL;
}

int osdp_cp_add_pd(osdp_t *ctx, int num_pd, const osdp_pd_info_t *info)
{
	input_check(ctx);
	input_check_not_tearing_down(ctx);
	input_check_not_running(ctx);
	input_check_not_sealed(ctx);
	struct osdp *cp_ctx = TO_OSDP(ctx);
	int rc;

	if (!num_pd || !info) {
		LOG_PRINT("num_pd must be > 0 and info cannot be NULL");
		return -1;
	}

	cp_ctx->running = true;
	rc = cp_add_pd(cp_ctx, num_pd, info);
	cp_ctx->running = false;
	if (rc) {
		LOG_PRINT("Failed to add PDs");
		return -1;
	}

	LOG_PRINT("Added %d PDs; TotalPDs:%d", num_pd, cp_ctx->_num_pd);
	return 0;
}

void osdp_cp_teardown(osdp_t *ctx)
{
	input_check(ctx);
	int i;
	struct osdp_pd *pd;
	struct osdp *cp_ctx = TO_OSDP(ctx);

	if (cp_ctx->tearing_down) {
		return; /* again, from a completion this teardown fired */
	}
	cp_ctx->tearing_down = true;

	for (i = 0; i < cp_ctx->_num_pd; i++) {
		pd = osdp_to_pd(cp_ctx, i);
		cp_drain_queue(pd, OSDP_COMPLETION_ABORTED);
		if (pd->engine_cmd) {
			/* An engine that never reached osdp_mp_finish(). Where
			 * an abort path did fire MP_DONE, the hook in
			 * osdp_mp_pd_notify() already cleared the slot, so
			 * this cannot double-complete. */
			const struct osdp_cmd *ecmd = pd->engine_cmd;

			pd->engine_cmd = NULL;
			cp_complete_engine_cmd(pd, ecmd,
					       OSDP_COMPLETION_ABORTED);
		}
		cp_trs_settle_answer(pd, OSDP_COMPLETION_ABORTED);
		cp_trs_settle_session(pd, OSDP_COMPLETION_ABORTED);
		cp_complete_cmd(pd, pd->active_cmd, OSDP_COMPLETION_ABORTED);
		pd->active_cmd = NULL;
		cp_complete_cmd(pd, pd->keyset_cmd, OSDP_COMPLETION_ABORTED);
		pd->keyset_cmd = NULL;
		if (is_capture_enabled(pd)) {
			osdp_packet_capture_finish(pd);
		}
		osdp_release_wiped(pd->file, sizeof(struct osdp_file));
		osdp_release_wiped(pd->piv, sizeof(struct osdp_piv));
		osdp_release_wiped(pd->bio, sizeof(struct osdp_bio));
#ifdef OPT_OSDP_RX_ZERO_COPY
		osdp_release_wiped(pd->rx_pkt, sizeof(struct osdp_rx_pkt));
#else
		osdp_release_wiped(pd->rx_rb, sizeof(struct osdp_rb));
#endif
	}

	if (cp_ctx->channel.close) {
		cp_ctx->channel.close(cp_ctx->channel.data);
	}

	/* One PD at a time: the whole array can outgrow a 16-bit int. */
	for (i = 0; i < cp_ctx->_num_pd; i++) {
		osdp_fill_zeros(osdp_to_pd(cp_ctx, i), sizeof(struct osdp_pd));
	}
#ifndef OPT_OSDP_STATIC
	osdp_free(cp_ctx->pd);
#endif
	osdp_release_wiped(cp_ctx, sizeof(struct osdp));
}

void osdp_cp_refresh(osdp_t *ctx)
{
	input_check(ctx);
	input_check_not_tearing_down_noret(ctx);
	input_check_not_running_noret(ctx);
	int next_pd_idx, refresh_count = 0;
	struct osdp_pd *pd;
	struct osdp *cp_ctx = TO_OSDP(ctx);

	cp_ctx->sealed = true;
	if (cp_ctx->_num_pd == 0) {
		return;
	}
	if (cp_ctx->_current_pd == NULL) {
		SET_CURRENT_PD(cp_ctx, 0);
	}
	cp_ctx->running = true;
	while (refresh_count < cp_ctx->_num_pd) {
		pd = cp_ctx->_current_pd;

		state_update(pd);

		/*
		 * On a shared multi-drop bus the CP must complete one PD's
		 * exchange before starting the next. Break while the channel
		 * is occupied with a send/reply/retry cycle.
		 */
		if (cp_phy_bus_is_busy(pd)) {
			break;
		}

		next_pd_idx = pd->idx + 1;
		if (next_pd_idx >= cp_ctx->_num_pd) {
			next_pd_idx = 0;
		}
		SET_CURRENT_PD(cp_ctx, next_pd_idx);
		refresh_count++;
	}
	cp_ctx->running = false;
}

int osdp_cp_set_event_callback(osdp_t *ctx, cp_event_callback_t cb, void *arg)
{
	input_check(ctx);
	input_check_not_sealed(ctx);
	TO_OSDP(ctx)->event_callback = cb;
	TO_OSDP(ctx)->event_callback_arg = arg;
	return 0;
}

int osdp_cp_set_command_completion_callback(osdp_t *ctx,
					    cp_command_completion_callback_t cb,
					    void *arg)
{
	input_check(ctx);
	input_check_not_sealed(ctx);
	TO_OSDP(ctx)->command_completion_callback = cb;
	TO_OSDP(ctx)->command_completion_callback_arg = arg;
	return 0;
}

int osdp_cp_submit_command(osdp_t *ctx, int pd_idx, const struct osdp_cmd *cmd)
{
	input_check(ctx, pd_idx);
	input_check_not_tearing_down(ctx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	return cp_submit_command(pd, cmd);
}

/*
 * Detach the queue, then drain the detached copy. A completion may submit or
 * flush, and must not mutate the list this loop is walking.
 * list_t holds only head/tail and node_t has no back-pointer to its list, so
 * taking the struct by value and re-initialising the live one is a safe O(1)
 * splice that needs no new c-utils API.
 */
static int cp_drain_queue(struct osdp_pd *pd,
			  enum osdp_completion_status status)
{
	queue_t drain = pd->cmd_queue;
	const struct osdp_cmd *cmd;
	queue_node_t *node;
	int count = 0;

	queue_init(&pd->cmd_queue);
	while (queue_dequeue(&drain, &node) == 0) {
		cmd = CONTAINER_OF(node, struct osdp_cmd, _node);
		cp_complete_cmd(pd, cmd, status);
		cp_cmd_free(pd, cmd);
		count++;
	}
	return count;
}

int osdp_cp_cancel(osdp_t *ctx, int pd_idx, enum osdp_mp_msg_type what)
{
	input_check(ctx, pd_idx);
	input_check_not_tearing_down(ctx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	/*
	 * Dispatch on what the app names, not on which engine happens to hold
	 * the completion slot: an operation that never took the slot is still
	 * on the wire and still cancellable. Each engine answers -1 when it is
	 * not running the named op.
	 */
	switch (what) {
	case OSDP_MP_MSG_FILE_TRANSFER:
		return osdp_file_tx_request_cancel(pd);
	case OSDP_MP_MSG_PIV:
	case OSDP_MP_MSG_GENAUTH:
	case OSDP_MP_MSG_CRAUTH:
		return osdp_piv_request_cancel(pd, (int)what);
	case OSDP_MP_MSG_BIOREAD:
		return osdp_bio_request_cancel(pd);
	default:
		LOG_ERR("Cancel: unknown multi-part type %d", (int)what);
		return -1;
	}
}

int osdp_cp_flush_commands(osdp_t *ctx, int pd_idx)
{
	input_check(ctx, pd_idx);
	input_check_not_tearing_down(ctx);
	struct osdp *cp_ctx = TO_OSDP(ctx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);
	bool was_running = cp_ctx->running;
	int count;

	cp_ctx->running = true;
	count = cp_drain_queue(pd, OSDP_COMPLETION_FLUSHED);
	cp_ctx->running = was_running;
	/*
	 * The band markers went out with the queue, so the tail is now wherever
	 * the state machine is: still inside a session that only a STOP can
	 * close, or outside one. This is what makes flush-then-STOP an abort.
	 */
	pd->trs.band_open = ISSET_FLAG(pd, PD_FLAG_TRS_ACTIVE) &&
			    pd->trs.stop_pending;
	return count;
}

int osdp_cp_trs_scan_enable(osdp_t *ctx, int pd_idx,
			    const struct osdp_trs_scan_params *params)
{
	input_check(ctx, pd_idx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);
	struct osdp_trs *trs = &pd->trs;

	trs->scan.mode0_dwell_ms = (params && params->mode0_dwell_ms) ?
		params->mode0_dwell_ms : OSDP_TRS_SCAN_MODE0_DWELL_MS;
	trs->scan.mode1_dwell_ms = (params && params->mode1_dwell_ms) ?
		params->mode1_dwell_ms : OSDP_TRS_SCAN_MODE1_DWELL_MS;
	trs->scan.hold_ms = (params && params->hold_ms) ?
		params->hold_ms : OSDP_TRS_SCAN_HOLD_MS;
	trs->scan.reader = params ? params->reader : 0;
	trs->scan.backoff_ms = 0;
	trs->scan.holding = false;
	trs->scan.tstamp = osdp_millis_now();
	/* A fresh scan reports the first presence it sees, whatever the
	 * previous one had already told the app. */
	trs->scan.last_status = OSDP_TRS_CARD_STATUS_UNKNOWN;
	trs->scan.warned = false;
	trs->scan.enabled = true;
	/*
	 * Whether this PD has a reader to scan is only known once its
	 * capabilities have been collected, and a scan is normally enabled at
	 * startup, before any PD is online. Warn now if the answer is already
	 * in; otherwise the capability report raises it when it arrives.
	 */
	if (pd->state == OSDP_CP_STATE_ONLINE) {
		osdp_trs_scan_note_capability(pd);
	}
	return 0;
}

int osdp_cp_trs_scan_disable(osdp_t *ctx, int pd_idx)
{
	input_check(ctx, pd_idx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	/* A probe in flight winds down on its own: with the scan off,
	 * osdp_trs_probe_expired() is immediately true and the next TRS tick
	 * restores the reader's default mode. */
	pd->trs.scan.enabled = false;
	pd->trs.scan.holding = false;
	pd->trs.scan.backoff_ms = 0;
	return 0;
}

int osdp_cp_trs_get_max_apdu_len(const osdp_t *ctx, int pd_idx)
{
	input_check(ctx, pd_idx);
	return osdp_trs_max_apdu_len(osdp_to_pd(ctx, pd_idx));
}

int osdp_cp_get_pd_id(const osdp_t *ctx, int pd_idx, struct osdp_pd_id *id)
{
	input_check(ctx, pd_idx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	memcpy(id, &pd->id, sizeof(struct osdp_pd_id));
	return 0;
}

int osdp_cp_get_capability(const osdp_t *ctx, int pd_idx, struct osdp_pd_cap *cap)
{
	input_check(ctx, pd_idx);
	int fc;
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	fc = cap->function_code;
	if (fc <= OSDP_PD_CAP_UNUSED || fc >= OSDP_PD_CAP_SENTINEL) {
		return -1;
	}

	cap->compliance_level = pd->cap[fc].compliance_level;
	cap->num_items = pd->cap[fc].num_items;
	return 0;
}

int osdp_cp_modify_flag(osdp_t *ctx, int pd_idx, uint32_t flags, bool do_set)
{
	input_check(ctx, pd_idx);
	/*
	 * INSTALL_MODE is absent by design: permitting SCBK-D is a
	 * provisioning-time decision that setup validated against the rest of
	 * the configuration, and there is nothing to re-decide on a live link.
	 * CAPTURE_PACKETS is absent too -- the capture context is opened at
	 * setup, so setting the flag later would leave it with nowhere to
	 * write.
	 */
	const uint32_t all_flags = (
		OSDP_FLAG_ENFORCE_SECURE |
		OSDP_FLAG_IGN_UNSOLICITED |
		OSDP_FLAG_ENABLE_NOTIFICATION |
		OSDP_FLAG_ALLOW_EMPTY_ENCRYPTED_DATA_BLOCK
	);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);
	uint32_t pd_flags = 0;

	if (flags & ~all_flags) {
		return -1;
	}

	if (flags & OSDP_FLAG_ENFORCE_SECURE) {
		/* One-way latch: an app may raise its guard on a running link,
		 * never lower it, and never raise it on a PD that has no key
		 * to raise it with -- setup rejects that pairing. */
		if (!do_set) {
			LOG_ERR("ENFORCE_SECURE cannot be cleared at runtime");
			return -1;
		}
		if (ISSET_FLAG(pd, PD_FLAG_SC_DISABLED)) {
			LOG_ERR("ENFORCE_SECURE needs an SCBK; this PD has"
				" none");
			return -1;
		}
		pd_flags |= PD_FLAG_ENFORCE_SECURE;
	}
	if (flags & OSDP_FLAG_IGN_UNSOLICITED) {
		pd_flags |= PD_FLAG_IGNORE_USR;
	}
	if (flags & OSDP_FLAG_ENABLE_NOTIFICATION) {
		pd_flags |= PD_FLAG_ENABLE_NOTIF;
	}
	if (flags & OSDP_FLAG_ALLOW_EMPTY_ENCRYPTED_DATA_BLOCK) {
		pd_flags |= PD_FLAG_ALLOW_EMPTY_EDB;
	}
	do_set ? SET_FLAG(pd, pd_flags) : CLEAR_FLAG(pd, pd_flags);
	return 0;
}

int osdp_cp_disable_pd(osdp_t *ctx, int pd_idx)
{
	input_check(ctx, pd_idx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	if (pd->state == OSDP_CP_STATE_DISABLED) {
		LOG_DBG("PD is already disabled");
		return -1;
	}

	if (test_request(pd, CP_REQ_DISABLE)) {
		LOG_DBG("PD disable request already pending");
		return -1;
	}

	make_request(pd, CP_REQ_DISABLE);
	return 0;
}

int osdp_cp_enable_pd(osdp_t *ctx, int pd_idx)
{
	input_check(ctx, pd_idx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	if (pd->state != OSDP_CP_STATE_DISABLED) {
		LOG_DBG("PD is already enabled");
		return -1;
	}

	if (test_request(pd, CP_REQ_ENABLE)) {
		LOG_DBG("PD enable request already pending");
		return -1;
	}

	make_request(pd, CP_REQ_ENABLE);
	return 0;
}

bool osdp_cp_is_pd_enabled(const osdp_t *ctx, int pd_idx)
{
	input_check(ctx);
	struct osdp_pd *pd;

	/* input_check()'s -1 for a bad index would read back as true. */
	if (pd_idx < 0 || pd_idx >= NUM_PD(ctx)) {
		LOG_PRINT("Invalid PD number %d", pd_idx);
		return false;
	}
	pd = osdp_to_pd(ctx, pd_idx);

	return pd->state != OSDP_CP_STATE_DISABLED;
}

int osdp_cp_set_scbk(osdp_t *ctx, int pd_idx, const uint8_t *scbk)
{
	input_check(ctx, pd_idx);
	struct osdp_pd *pd = osdp_to_pd(ctx, pd_idx);

	if (pd->state != OSDP_CP_STATE_DISABLED ||
	    test_request(pd, CP_REQ_ENABLE)) {
		LOG_ERR("The SCBK can only be set while the PD is disabled");
		return -1;
	}
	if (ISSET_FLAG(pd, PD_FLAG_SC_DISABLED)) {
		LOG_ERR("PD was set up without an SCBK");
		return -1;
	}
	/* A held KEYSET settles against the key it was sent under. */
	if (ISSET_FLAG(pd, PD_FLAG_SCBK_STAGED) ||
	    ISSET_FLAG(pd, PD_FLAG_KEYSET_PENDING)) {
		LOG_ERR("A KEYSET has not completed; refusing SCBK");
		return -1;
	}
	if (!osdp_scbk_is_usable(scbk)) {
		LOG_ERR("SCBK is SCBK-D or all zeros");
		return -1;
	}
	memcpy(pd->sc.scbk, scbk, sizeof(pd->sc.scbk));
	return 0;
}

/* Export the CP command queue and state machine to the unit tests. */
OSDP_TEST_ALIAS(cp_cmd_enqueue);
OSDP_TEST_ALIAS(cp_phy_state_update);
OSDP_TEST_ALIAS(state_update);
OSDP_TEST_ALIAS(get_next_ok_state);
OSDP_TEST_ALIAS(get_next_err_state);
OSDP_TEST_ALIAS(cp_cmd_failure_is_soft);

/* Export the CP frame codecs to out-of-module drivers (tests, embedders). */
OSDP_TEST_ALIAS(cp_build_command);
OSDP_TEST_ALIAS(cp_decode_response);

#ifdef UNIT_TESTING
const int CP_ERR_DEFER = OSDP_CP_ERR_DEFER;
const int CP_ERR_CAN_YIELD = OSDP_CP_ERR_DEFER;
const int CP_ERR_INPROG = OSDP_CP_ERR_INPROG;
#endif /* UNIT_TESTING */
