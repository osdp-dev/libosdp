/*
 * Copyright (c) 2021-2026 Siddharth Chandrasekaran <sidcha@osdp.dev>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _OSDP_FILE_H_
#define _OSDP_FILE_H_

#include "osdp_common.h"
#include "osdp_multipart.h"

#define TO_FILE(pd) (pd)->file

/**
 * @brief OSDP specified file transfer command payload.
 */
PACK(struct osdp_cmd_file_xfer {
	uint8_t type; /**< File transfer type: 1=opaque, 2..127 reserved, 128..255 private use. */
	uint32_t size; /**< File size in little-endian format. */
	uint32_t offset; /**< Offset in the file for the current message. */
	uint16_t length; /**< Length of the data section in this command. */
	uint8_t data[]; /**< Variable-length file contents. */
});

/**
 * @brief OSDP specified file transfer status payload.
 */
PACK(struct osdp_cmd_file_stat {
	uint8_t control; /**< Control flags: bit-0 interleave, bit-1 leave secure channel, bit-2 separate poll response available. */
	uint16_t delay; /**< Requested delay in milliseconds before the next CMD_FILETRANSFER message. */
	int16_t status; /**< Transfer status: 0 proceed, 1 processed, 2 rebooting, 3 finishing, -1 abort, -2 unrecognized, -3 malformed. */
	uint16_t rx_size; /**< Alternate maximum CMD_FILETRANSFER size, or 0 to keep the current value. */
});

struct osdp_file {
	uint32_t flags;
	int file_id;
	struct osdp_multipart mp; /* owns state/offset/total/codec/abort/wait */
	bool is_open;
	/*
	 * CP: submitted, not opened yet. The open runs on the refresh that
	 * sends the first FILETRANSFER, so the submit never waits on the
	 * application. The engine is armed meanwhile, which keeps every busy
	 * check and abort path counting the transfer as active.
	 */
	bool open_pending;
	bool keep_alive_pending; /* PD: last frame was a zero-length ping */
	bool write_failed; /* PD: app write() failed; answer with an abort */
	tick_t finalize_tstamp; /* PD: when finalize first said "not yet" */
	int errors;
	/*
	 * Set while file_transition_done() runs, which includes the completion
	 * callback it fires. The engine is already at OSDP_MP_DONE by then, so
	 * the "a transfer is active" guard no longer holds and a transfer
	 * started from that callback would be wiped by the file_state_reset()
	 * still to come. This latch refuses it instead.
	 */
	bool in_terminal;
	struct osdp_file_ops ops;
};

static inline bool osdp_file_tx_is_active(struct osdp_pd *pd)
{
	struct osdp_file *f = TO_FILE(pd);

	return f && osdp_mp_is_active(&f->mp);
}

int osdp_file_cmd_tx_build(struct osdp_pd *pd, uint8_t *buf, int max_len);
int osdp_file_cmd_tx_decode(struct osdp_pd *pd, uint8_t *buf, int len);
int osdp_file_cmd_stat_decode(struct osdp_pd *pd, uint8_t *buf, int len);
int osdp_file_cmd_stat_build(struct osdp_pd *pd, uint8_t *buf, int max_len);
int osdp_file_tx_command(struct osdp_pd *pd, int file_id, uint32_t flags);
int osdp_file_tx_get_command(struct osdp_pd *pd);
/* Ask a running transfer to stop; -1 if none is running. */
int osdp_file_tx_request_cancel(struct osdp_pd *pd);
void osdp_file_tx_abort(struct osdp_pd *pd);

#endif /* _OSDP_FILE_H_ */
