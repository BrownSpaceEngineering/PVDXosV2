/**
 * cfdp_task.c
 *
 * RTOS task for CFDP functionality
 *
 * Created: April 26, 2026
 * Modified: May 10, 2026
 * Authors: Noah Shepard, Avinash Patel
 */

#include "cfdp_task.h"

#include <string.h>

#include "cfdp_pdu.h"
#include "cfdp_timer.h"
#include "cfdp_utils.h"
#include "checks/device_checks.h"
#include "drivers/arducam/arducam_driver.h"
#include "globals.h"
#include "libraries/cmd_dispatcher/cmd_dispatcher.h"
#include "logging.h"
#include "rtc_driver.h"
#include "state_machine.h"
#include "task_list.h"
#include "tasks/perovskite/perovskite_task.h"

/* ---------- DISPATCHABLE FUNCTIONS (sent as commands through the command
 * dispatcher task) ---------- */

// cfdp_put_t is packed so a command doesn't grow to hold it
_Static_assert(sizeof(cfdp_put_t) <= sizeof(uint32_t), "cfdp_put_t must not grow command_data_t");

status_t cfdp_find_file(const cfdp_put_t *put, mram_region_t *p_region, uint32_t *p_offset, uint32_t *p_size) {
    switch ((cfdp_file_t)put->file) {
        case CFDP_FILE_IMAGE:
            // capture_mram() saves the length in a record once the whole image is written
            *p_region = MRAM_REGION_CAMERA;
            *p_offset = ARDUCAM_MRAM_IMAGE_OFFSET;
            return arducam_mram_image_length(p_size);
        case CFDP_FILE_PEROVSKITE:
            // Every sweep is the same size; the record header around it just confirms the slot holds one
            *p_region = MRAM_REGION_PEROVSKITE;
            *p_size = sizeof(perovskite_sweep_t);
            return perovskite_sweep_mram_offset(put->index, p_offset);
        default:
            return ERROR_BAD_ARGS;
    }
}

// Only called while no transaction is active, since the main loop only reads the command queue then
void cfdp_put_request(const cfdp_put_t *put) {
    mram_region_t region;
    uint32_t offset;
    uint32_t size;
    status_t status = cfdp_find_file(put, &region, &offset, &size);
    if (status != SUCCESS) {
        warning("cfdp put: no file %u (index %u) in MRAM (status %d), dropping put\n", put->file, put->index, status);
        return;
    }

    cfdp_transaction_t *txn = cfdp_alloc_transaction();

    if (txn == NULL) {
        warning("cfdp put: a transaction is already active, dropping put\n");
        return;
    }

    uint32_t seq_num = next_seq_num();

    info("cfdp_put: seq #%u, file %u (index %u), %lu bytes\n", seq_num, put->file, put->index, size);

    txn->transaction_id.entity_id = ENTITY_ID_SPACECRAFT;
    txn->transaction_id.seq_num = seq_num;
    txn->stream = (radio_stream_t)put->stream;
    txn->dest_entity_id = ENTITY_ID_GROUND;
    txn->file_size = size;
    txn->file_offset = 0;
    txn->state = CFDP_SEND_STATE_METADATA_SEND;
    txn->direction = CFDP_SEND;
    // Every file is sent acknowledged (class 2). Telemetry doesn't go through CFDP: the UHF task beacons it
    txn->reliable_mode = true;
    txn->source_filename = (cfdp_lv_t){.length = 0, .value = NULL};
    txn->dest_filename = (cfdp_lv_t){.length = 0, .value = NULL};
    txn->file = put->file;
    txn->file_data = NULL; // Read from MRAM as it's sent
    txn->file_mram_region = region;
    txn->file_mram_offset = offset;
    txn->checksum = 0;
    txn->checksum_offset = 0;
    txn->checksum_type = 0;
    txn->condition_code = CFDP_COND_NOERROR;

    start_timer(cfdp_mem.inactivity_timer_handle);
}

// State machine inputs cleared once a file is delivered (static: the task manager reads them after the command is sent)
static input_update_data_t image_downlinked_input = {
    .input_update_bitmask = INPUT_UPDATE_BIT(PHOTO_READY_DOWNLINK_UPDATE),
    .new_values = {.photo_taken_for_downlink = false},
};
static input_update_data_t perovskite_downlinked_input = {
    .input_update_bitmask = INPUT_UPDATE_BIT(PEROVSKITE_READY_DOWNLINK_UPDATE),
    .new_values = {.perovskite_data_ready_for_downlink = false},
};

void cfdp_clear_downlink_input(cfdp_file_t file) {
    input_update_data_t *p_update;
    switch (file) {
        case CFDP_FILE_IMAGE:
            p_update = &image_downlinked_input; // Lets the next picture be taken
            break;
        case CFDP_FILE_PEROVSKITE:
            p_update = &perovskite_downlinked_input; // Only reported: sweeps are taken on a schedule anyway
            break;
        default:
            return;
    }

    command_t cmd = get_state_input_update_command(p_update);
    status_t status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        warning("cfdp: failed to clear the downlink input of file %u (status %d)\n", file, status);
    }
}

// Whether a delivered sweep is the newest one in MRAM. SEND_IV_CURVE sends every sweep oldest first, so the newest is
// sent last; and no sweep is taken during a pass (CFDP only runs in the pass states), so it can't change meanwhile
static bool cfdp_sent_newest_sweep(const cfdp_transaction_t *txn) {
    uint8_t slots[PEROVSKITE_SLOT_COUNT];
    const uint8_t count = perovskite_sweep_slots_oldest_first(slots);
    uint32_t newest_offset;
    return count > 0 && perovskite_sweep_mram_offset(slots[count - 1U], &newest_offset) == SUCCESS &&
        txn->file_mram_offset == newest_offset;
}

// TODO: a FIN arriving after its txn was dropped (pass ended) is ACKed as stale but doesn't clear the input
void cfdp_send_complete(const cfdp_transaction_t *txn) {
    if (txn->direction != CFDP_SEND || txn->condition_code != CFDP_COND_NOERROR || !txn->delivery_complete) {
        return;
    }
    info("cfdp: file %u downlinked\n", txn->file);

    // Every sweep is sent as its own file: perovskite_data_ready_for_downlink only clears with the newest one, since
    // nothing tracks which of the older ones the ground has
    if ((cfdp_file_t)txn->file == CFDP_FILE_PEROVSKITE && !cfdp_sent_newest_sweep(txn)) {
        return;
    }
    cfdp_clear_downlink_input((cfdp_file_t)txn->file);
}

command_t get_cfdp_put_command(cfdp_file_t file, uint8_t index, radio_stream_t stream) {
    return (command_t){
        .target = p_cfdp_task,
        .operation = OPERATION_CFDP_PUT,
        .data = {.cfdp_put = (cfdp_put_t){.file = (uint8_t)file, .index = index, .stream = (uint8_t)stream}},
        .data_type = CMD_CFDP_PUT,
        .result = PROCESSING,
    };
}

/**
 * \fn cfdp_cancel
 *
 * \brief Asks the CFDP task to cancel its active transaction, if it has one. Safe to call from any task
 */
void cfdp_cancel(void) {
    if (p_cfdp_task->handle != NULL) {
        xTaskNotify(p_cfdp_task->handle, CFDP_NOTIFY_CANCEL, eSetBits);
    }
}

// Run by the CFDP task when it gets a CFDP_NOTIFY_CANCEL
void cfdp_cancel_request(void) {
    if (!cfdp_txn_store.active) {
        warning("cfdp cancel: no active txn\n");
        return;
    }

    cfdp_transaction_t *txn = &cfdp_txn_store.txn;
    cfdp_direction_t dir = txn->direction;
    info("cfdp cancel: cancelling txn %lu\n", txn->transaction_id.seq_num);

    txn->condition_code = CFDP_COND_CANCEL_REQ;
    if (dir == CFDP_SEND) {
        cfdp_send_eof(txn);
    } else {
        cfdp_send_fin(txn);
    }

    if (txn->reliable_mode) {
        txn->state = (dir == CFDP_SEND) ? CFDP_SEND_STATE_WAIT_ACK : CFDP_RECV_STATE_WAIT_FIN_ACK;
        txn->ack_retransmit_counter = 0;
        arm_retransmit(txn);
    } else {
        cfdp_free_transaction();
    }
}

/* ---------- NON-DISPATCHABLE FUNCTIONS (do not go through the command
 * dispatcher) ---------- */

/**
 * \fn exec_command_cfdp_request
 *
 * \brief Executes function corresponding to the command
 *
 * \param p_cmd a pointer to a command containing information for processing
 */
void exec_command_cfdp_request(command_t *const p_cmd) {
    if (p_cmd->target != p_cfdp_task) {
        fatal("cfdp request: command target is not cfdp! target: %d operation: %d\n", p_cmd->target, p_cmd->operation);
    }
    switch (p_cmd->operation) {
        case OPERATION_CFDP_PUT:
            cfdp_put_request(&p_cmd->data.cfdp_put);
            break;
        default:
            warning("cfdp request: invalid operation for cfdp! operation %d\n", p_cmd->operation);
    }
}

/* ---------- PDU directive handlers (called from cfdp_process_pdu) ----------
 */

static void handle_filedata_pdu(cfdp_transaction_t *txn, const uint8_t *pdu_data, size_t pdu_data_sz, bool largefile,
                                bool segment_metadata_field) {
    if (txn == NULL || txn->direction != CFDP_RECV) {
        warning("cfdp: file data pdu for unknown/non-recv txn\n");
        return;
    }

    if (txn->state == CFDP_RECV_STATE_MISSING_MD) {
        info("cfdp: disregarding file data pdu for txn w/o metadata\n");
        return;
    }

    cfdp_pdu_filedata_t fd;
    if (cfdp_pdu_filedata_parse(pdu_data, pdu_data_sz, largefile, segment_metadata_field, &fd) < 0) {
        warning("cfdp: failed to parse file data pdu\n");
        return;
    }

    if (fd.data.len == 0) {
        reset_timer(cfdp_mem.inactivity_timer_handle);
        return;
    }

    bool stored = (txn->file_data != NULL) && (fd.offset <= txn->file_size) && (fd.data.len <= txn->file_size - fd.offset);

    if (stored) {
        memcpy(txn->file_data + fd.offset, fd.data.data, fd.data.len);
    } else {
        warning(
            "cfdp: file data pdu out of range for file, dropping (offset=%zu "
            "len=%zu size=%zu)\n",
            fd.offset, fd.data.len, txn->file_size);
        reset_timer(cfdp_mem.inactivity_timer_handle);
        return;
    }

    info("processing fd pdu (offset=%zu len=%zu size=%zu)\n", fd.offset, fd.data.len, txn->file_size);
    if (fd.offset == txn->file_offset) {
        txn->file_offset += fd.data.len;
    } else if (fd.offset < txn->file_offset) {
        size_t gap_index;
        while ((gap_index = cfdp_nak_buf_get_index(&txn->nak_buf, fd.offset, fd.data.len)) != CFDP_MAX_SEGMENT_REQUESTS) {
            cfdp_pdu_segment_request_t seg = txn->nak_buf.segments[gap_index];

            if (fd.offset > seg.start_offset && fd.offset + fd.data.len < seg.end_offset) {
                if (txn->nak_buf.size < CFDP_MAX_SEGMENT_REQUESTS) {
                    txn->nak_buf.segments[gap_index] =
                        (cfdp_pdu_segment_request_t){.start_offset = seg.start_offset, .end_offset = fd.offset};
                    cfdp_nak_buf_push(&txn->nak_buf,
                                      (cfdp_pdu_segment_request_t){.start_offset = fd.offset + fd.data.len, .end_offset = seg.end_offset});
                } else {
                    warning(
                        "cfdp: no room to split gap in NAK buffer, fd pdu "
                        "disregarded\n");
                }
                break;
            } else if (fd.offset > seg.start_offset) {
                txn->nak_buf.segments[gap_index] = (cfdp_pdu_segment_request_t){.start_offset = seg.start_offset, .end_offset = fd.offset};

            } else if (fd.offset + fd.data.len < seg.end_offset) {
                txn->nak_buf.segments[gap_index] =
                    (cfdp_pdu_segment_request_t){.start_offset = fd.offset + fd.data.len, .end_offset = seg.end_offset};
                break;
            } else {
                txn->nak_buf.segments[gap_index] = txn->nak_buf.segments[txn->nak_buf.head];
                txn->nak_buf.size -= 1;
                txn->nak_buf.head = (txn->nak_buf.head == 0) ? CFDP_MAX_SEGMENT_REQUESTS - 1 : txn->nak_buf.head - 1;
            }
        }
    } else {
        if (txn->nak_buf.size < CFDP_MAX_SEGMENT_REQUESTS) {
            cfdp_nak_buf_push(&txn->nak_buf, (cfdp_pdu_segment_request_t){.start_offset = txn->file_offset, .end_offset = fd.offset});
            txn->file_offset = fd.offset + fd.data.len;
        } else {
            warning(
                "cfdp: no room to properly update NAK buffer, therefore the fd "
                "pdu will be disregarded\n");
        }
    }

    reset_timer(cfdp_mem.inactivity_timer_handle);
}

static void handle_eof_pdu(cfdp_transaction_t *txn, const uint8_t *pdu_data, uint16_t pdu_data_length) {
    if (txn == NULL || txn->direction != CFDP_RECV) {
        warning("cfdp: eof pdu for unknown/non-recv txn\n");
        return;
    }

    // drop if already recieved an EOF.

    cfdp_pdu_eof_t eof;
    if (cfdp_pdu_eof_parse(pdu_data, pdu_data_length, false, &eof) < 0) {
        warning("cfdp: failed to parse eof pdu\n");
        return;
    }

    if (eof.condition_code != CFDP_COND_NOERROR) {
        cfdp_send_ack(txn, CFDP_DIR_EOF, 0, eof.condition_code, 0x01);
        txn->state = CFDP_RECV_STATE_ERR;
        return;
    }

    if (txn->state == CFDP_RECV_STATE_MISSING_MD) {
        info("disregarding cond code 0 ack while missing metadata\n");
        return;
    }

    if (eof.filesize > CFDP_FILE_BUFF_SZ) {
        info("disregarding eof with file size larger than max buffer size: %lu\n", eof.filesize);
        return;
    }

    txn->file_size = eof.filesize;
    txn->expected_checksum = eof.checksum;
    reset_timer(cfdp_mem.inactivity_timer_handle);

    cfdp_send_ack(txn, CFDP_DIR_EOF, 0, CFDP_COND_NOERROR, 0x01);

    // must update nak buffer to include gap from most recently recved to end.

    if (txn->eof_acked)
        return;

    txn->eof_acked = true;

    if (txn->file_offset < txn->file_size) {
        cfdp_pdu_segment_request_t req = (cfdp_pdu_segment_request_t){.start_offset = txn->file_offset, .end_offset = txn->file_size};
        cfdp_nak_buf_push(&txn->nak_buf, req);
        txn->file_offset = txn->file_size;
    }

    if (txn->reliable_mode && txn->nak_buf.size > 0) {
        txn->state = CFDP_RECV_STATE_SEND_NAK;
        txn->checksum = eof.checksum;
        arm_retransmit(txn);
    } else {
        uint32_t computed = (txn->file_data != NULL) ? cfdp_calculate_modular_checksum(txn) : 0;
        if (txn->checksum_type == 0 && computed != eof.checksum) {
            warning(
                "cfdp: checksum mismatch; computed = 0x%08lx expected = "
                "0x%08lx\n",
                computed, eof.checksum);
            txn->condition_code = CFDP_COND_FILE_CHECKSUM_FAIL;
            txn->checksum = eof.checksum;
            cfdp_send_fin(txn);
            if (!txn->reliable_mode) {
                txn->state = CFDP_RECV_STATE_ERR;
                return;
            }
            txn->state = CFDP_RECV_STATE_SEND_FIN;
            arm_retransmit(txn);
            return;
        }
        txn->checksum = eof.checksum;
        info("cfdp: checksum verified; computed = 0x%08lx expected = 0x%08lx\n", computed, eof.checksum);
        txn->state = txn->reliable_mode ? CFDP_RECV_STATE_SEND_FIN : CFDP_RECV_STATE_DONE;
    }
}

static void handle_finished_pdu(cfdp_transaction_t *txn, const uint8_t *pdu_data, size_t pdu_data_sz) {
    if (txn == NULL || txn->direction != CFDP_SEND) {
        warning("cfdp: finished pdu for unknown/non-send txn\n");
        return;
    }

    cfdp_pdu_finished_t fin;
    if (cfdp_pdu_finished_parse(pdu_data, pdu_data_sz, &fin) < 0) {
        warning("cfdp: unable to parse finished PDU\n");
        return; // fin isn't filled in; the ground resends the FIN until it gets our ACK
    }

    info("cfdp: recved fin w/ code: %d, delivery %s\n", fin.condition_code, fin.delivery_code ? "incomplete" : "complete");
    txn->delivery_complete = (fin.delivery_code == 0);

    if (fin.condition_code != CFDP_COND_NOERROR) {
        txn->state = CFDP_SEND_STATE_ERR;
        cfdp_send_ack(txn, CFDP_DIR_FINISHED, 0, fin.condition_code, 0x01);
    } else {
        txn->state = CFDP_SEND_STATE_DONE;
        cfdp_send_ack(txn, CFDP_DIR_FINISHED, 0, fin.condition_code, 0x01);
    }

    reset_timer(cfdp_mem.inactivity_timer_handle);
}

static void handle_ack_pdu(cfdp_transaction_t *txn, const uint8_t *pdu_data, size_t pdu_data_sz) {
    if (txn == NULL) {
        warning("cfdp: ack pdu for unknown txn\n");
        return;
    }

    if (txn->state != CFDP_RECV_STATE_WAIT_FIN_ACK && txn->state != CFDP_SEND_STATE_WAIT_ACK) {
        info("disregarding unexpected ack pdu\n");
        return;
    }

    if (pdu_data_sz < 2) {
        warning("cfdp: ack pdu too short: %d\n", pdu_data_sz);
        return;
    }

    cfdp_pdu_ack_t ack;
    cfdp_pdu_ack_parse(pdu_data, pdu_data_sz, &ack);

    // Only the ACK we're waiting for stops the retransmits, or a stray one would leave us waiting with nothing resent
    bool eof_ack = ack.directive_code == CFDP_DIR_EOF && txn->state == CFDP_SEND_STATE_WAIT_ACK;
    bool fin_ack = ack.directive_code == CFDP_DIR_FINISHED && txn->state == CFDP_RECV_STATE_WAIT_FIN_ACK;
    if (!eof_ack && !fin_ack) {
        info("cfdp: disregarding ack for directive %u\n", ack.directive_code);
        return;
    }

    disarm_retransmit(txn);
    txn->ack_retransmit_counter = 0;

    info("cfdp: eof/fin condition code: %d\n", ack.condition_code);

    if (eof_ack) {
        txn->state = txn->reliable_mode ? CFDP_SEND_STATE_WAIT_FIN : CFDP_SEND_STATE_DONE;
        txn->eof_acked = true;
    } else {
        if (ack.condition_code != CFDP_COND_NOERROR) {
            txn->state = CFDP_RECV_STATE_ERR;
        } else {
            txn->state = CFDP_RECV_STATE_DONE;
        }
    }

    reset_timer(cfdp_mem.inactivity_timer_handle);
}

static void handle_metadata_pdu(cfdp_transaction_t *txn, const uint8_t *pdu_data, size_t pdu_data_sz) {
    // Processes metadata if it hasn't been recieved yet, otherwise disregard;
    if (txn != NULL) {
        if (txn->state != CFDP_RECV_STATE_MISSING_MD) {
            warning(
                "cfdp: duplicate metadata pdu for existing txn \xe2\x80\x94 "
                "ignored\n");
            return;
        }

        if (pdu_data_sz < 2) {
            warning("cfdp: metadata pdu too short to parse\n");
        }

        cfdp_pdu_metadata_t meta;
        if (cfdp_pdu_metadata_parse(pdu_data, pdu_data_sz, &meta) < 0) {
            warning("cfdp: failed to parse metadata\n");
            return;
        }

        if (meta.file_length > CFDP_FILE_BUFF_SZ) {
            warning("cfdp: incoming file larger than supported size\n");
            return;
        }
        uint8_t *data = cfdp_file_buff;
        disarm_retransmit(txn);
        txn->state = CFDP_RECV_STATE_WAIT_EOF;
        txn->file_size = meta.file_length;
        txn->file_offset = 0;
        txn->checksum_type = meta.checksum_type;
        txn->nak_buf.head = 0;
        txn->nak_buf.tail = 0;
        txn->nak_buf.size = 0;
        txn->file_data = data;
    }
}

static void handle_nak_pdu(cfdp_transaction_t *txn, const uint8_t *pdu_data, size_t pdu_data_sz) {
    if (txn == NULL || txn->direction != CFDP_SEND) {
        warning("cfdp: nak pdu for unknown/non-send txn\n");
        return;
    }
    if (pdu_data_sz < 8) {
        warning("cfdp: nak pdu too short\n");
        return;
    }
    const uint8_t *nak_body = pdu_data;
    cfdp_pdu_nak_t nak;
    cfdp_pdu_nak_parse(nak_body, 8, &nak);

    if (nak.start_of_scope == 0 && nak.end_of_scope == 0) {
        info("processing metadata NAK\n");
        txn->state = CFDP_SEND_STATE_METADATA_SEND;
        reset_timer(cfdp_mem.inactivity_timer_handle);
        return;
    }

    bool want_metadata = false;
    size_t nak_body_sz = pdu_data_sz;
    uint32_t seg_count = (nak_body_sz - 8) / 8;
    for (uint32_t i = 0; i < seg_count && i < CFDP_MAX_SEGMENT_REQUESTS; i++) {
        const uint8_t *s = nak_body + 8 + (i * 8);
        cfdp_pdu_segment_request_t seg;
        cfdp_pdu_segment_request_parse(s, 8, &seg);
        if (seg.start_offset == 0 && seg.end_offset == 0) {
            want_metadata = true;
        } else if (seg.start_offset >= seg.end_offset || seg.end_offset > txn->file_size) {
            // cfdp_resend copies these offsets straight out of file_data, so they must lie within the file
            warning("cfdp: dropping out of range nak segment (start=%lu end=%lu size=%lu)\n", seg.start_offset, seg.end_offset,
                    txn->file_size);
        } else {
            cfdp_nak_buf_push(&txn->nak_buf, seg);
        }
    }
    // METADATA_SEND moves on to FILE_SEND, which resends the segments pushed above
    if (want_metadata) {
        txn->state = CFDP_SEND_STATE_METADATA_SEND;
    } else if (txn->eof_acked) {
        txn->state = CFDP_SEND_STATE_WAIT_FIN;
    } else {
        txn->state = CFDP_SEND_STATE_FILE_SEND;
    }

    reset_timer(cfdp_mem.inactivity_timer_handle);
}

// Whether an incoming transfer is newer than the last one accepted from the ground
static bool ground_seq_is_newer(uint32_t seq_num) {
    return !cfdp_txn_store.have_ground_seq || seq_num > cfdp_txn_store.last_ground_seq;
}

static void accept_ground_seq(uint32_t seq_num) {
    cfdp_txn_store.have_ground_seq = true;
    cfdp_txn_store.last_ground_seq = seq_num;
}

// The ground only starts a transfer while we're busy to interrupt us, so the incoming transfer replaces the active
// transaction. An interrupted send isn't restarted
static void override_transaction(void) {
    cfdp_transaction_t *txn = &cfdp_txn_store.txn;
    warning("cfdp: incoming transfer overrides txn %lu\n", txn->transaction_id.seq_num);

    if (txn->direction == CFDP_SEND) {
        // Best effort: we don't wait for the EOF's ACK. Track it as stale so the ground's FIN still gets ACKed
        txn->condition_code = CFDP_COND_CANCEL_REQ;
        cfdp_send_eof(txn);
        fin_txn_buf_push(&cfdp_fin_txn,
                         (fin_txn_t){.seq_num = txn->transaction_id.seq_num, .src_entity_id = txn->transaction_id.entity_id});
    }

    cfdp_free_transaction();
}

/**
 * \fn cfdp_process_pdu
 *
 * \brief Processes incoming raw PDU and updates cfdp_txn_store
 *
 * \param raw a pointer to the incoming data
 * \param sz the size in octets of the data
 * \param vcid the USLP virtual channel the PDU was received on
 */
void cfdp_process_pdu(uint8_t *raw, size_t sz, uint8_t vcid) {
    cfdp_pdu_header_t header;
    size_t header_size;
    const uint8_t *pdu_data;
    int bytes_read = cfdp_pdu_header_parse(raw, sz, &header);

    if (bytes_read < 0) {
        warning("cfdp: incoming pdu of invalid size\n");
        return;
    }

    // USLP's frame check already covers the PDU, so we don't support CFDP's own CRC
    if (header.crc) {
        warning("cfdp: dropping pdu with a CRC\n");
        return;
    }

    header_size = (size_t)bytes_read;
    pdu_data = raw + header_size;

    if (header.pdu_data_length > sz - header_size) {
        warning("cfdp: labeled pdu size does not match to recved len\n");
        return;
    }
    size_t pdu_data_sz = header.pdu_data_length;

    // get PDU type
    uint8_t dir_code = 0;

    if (header.pdu_type == 0) {
        dir_code = raw[header_size];
        pdu_data++;
        if (pdu_data_sz == 0) {
            info("pdu too short, no directive code!");
            return;
        }
        pdu_data_sz--;
    }

    cfdp_transaction_t *txn = cfdp_find_transaction(header.source_entity_id, header.transaction_seq);
    // The ground only starts file transfers to us on the uplink command VC; its replies to our files arrive on another VC
    bool on_uplink_cmd_vc = (vcid == radio_routes[RADIO_STREAM_UPLINK_CMD].vcid);

    if (txn == NULL) {
        if (dir_code == CFDP_DIR_FINISHED) {
            for (size_t i = 0; i < CFDP_SAVED_TXNS; ++i) {
                if (cfdp_fin_txn.txns[i].src_entity_id == header.source_entity_id &&
                    cfdp_fin_txn.txns[i].seq_num == header.transaction_seq) {
                    cfdp_pdu_finished_t fin;
                    if (cfdp_pdu_finished_parse(pdu_data, pdu_data_sz, &fin) < 0) {
                        warning("cfdp: unable to parse finished PDU\n");
                        return; // fin isn't filled in; the ground resends the FIN until it gets our ACK
                    }
                    cfdp_send_stale_ack(&header, fin.condition_code);
                    info("cfdp: sending stale ack for txn id: %d\n", header.transaction_seq);
                    return;
                }
            }
            warning("cfdp: txn: %d is not a stale txn\n", header.transaction_seq);
        }
        if (dir_code != CFDP_DIR_METADATA) {
            // Only request metadata when we'd be the receiver of this
            // transaction (file data or EOF arrived before metadata) and the
            // transaction is acknowledged mode. Never answer
            // ACK/NAK/Finished/Prompt/ Keep Alive for an unknown txn, or two
            // entities will NAK each other forever.
            bool is_receiver_pdu = (header.pdu_type == CFDP_PDU_TYPE_FILEDATA) || (dir_code == CFDP_DIR_EOF);
            if (is_receiver_pdu && header.transmission_mode == 0) {
                if (!on_uplink_cmd_vc) {
                    warning("cfdp: dropping pdu for a new incoming transaction on VC %u\n", vcid);
                    return;
                }

                // Only Metadata can override an active transaction, so this only starts one when we're idle
                cfdp_transaction_t *new_txn = cfdp_alloc_transaction();
                if (new_txn == NULL) {
                    warning("cfdp: busy, dropping pdu for new recv txn %lu w/o metadata\n", header.transaction_seq);
                    return;
                }
                accept_ground_seq(header.transaction_seq);
                // cfdp_alloc_transaction zeroed the rest
                new_txn->transaction_id.entity_id = header.source_entity_id;
                new_txn->transaction_id.seq_num = header.transaction_seq;
                new_txn->dest_entity_id = header.dest_entity_id;
                new_txn->stream = RADIO_STREAM_UPLINK_CMD;
                new_txn->state = CFDP_RECV_STATE_MISSING_MD;
                new_txn->direction = CFDP_RECV;
                new_txn->reliable_mode = (header.transmission_mode == 0);
                new_txn->source_filename = (cfdp_lv_t){.length = 0, .value = NULL};
                new_txn->dest_filename = (cfdp_lv_t){.length = 0, .value = NULL};
                new_txn->condition_code = CFDP_COND_NOERROR;
                new_txn->file_data = NULL;

                cfdp_send_metadata_nak(&header);
                cfdp_nak_buf_push(&new_txn->nak_buf, (cfdp_pdu_segment_request_t){.start_offset = 0, .end_offset = 0});

                start_timer(cfdp_mem.inactivity_timer_handle);
                arm_retransmit(new_txn);

                info("setup up new transaction w/o metadata\n");
                return;
            }
            warning(
                "cfdp: unable to process incoming pdu of type %x from "
                "unrecognized transaction\n",
                dir_code);
            return;
        }

        // create new receive-side transaction from incoming Metadata PDU
        if (!on_uplink_cmd_vc) {
            warning("cfdp: dropping metadata for a new incoming transaction on VC %u\n", vcid);
            return;
        }

        if (pdu_data_sz < 2) {
            warning("cfdp: metadata pdu too short to parse\n");
            return;
        }
        // Skip the directive code byte before parsing the metadata body.
        cfdp_pdu_metadata_t meta;
        if (cfdp_pdu_metadata_parse(pdu_data, pdu_data_sz, &meta) < 0) {
            warning("cfdp: failed to parse metadata pdu\n");
            return;
        }

        if (header.largefile != 0 || header.segmentation_control != 0) {
            warning("cfdp: unsupported transaction type, rejecting\n");
            // need to send a fin here to show that we recieved the transaction,
            // but are not accepting it
            cfdp_send_reject_fin(&header, &meta, CFDP_COND_INVALID_TRANSMISSION);
            return;
        }

        if (meta.checksum_type != 0x00 && meta.checksum_type != 0x0F) {
            warning("cfdp: unsported checksum type, rejecting\n");
            cfdp_send_reject_fin(&header, &meta, CFDP_COND_BAD_CHECKSUM);
            return;
        }

        if (meta.file_length > CFDP_FILE_BUFF_SZ) {
            warning("cfdp: incoming file larger than supported size\n");
            cfdp_send_reject_fin(&header, &meta, CFDP_COND_FILE_SIZEERROR);
            return;
        }

        // The active transaction owns cfdp_file_buff, so override it before this transfer takes it
        if (cfdp_txn_store.active) {
            if (!ground_seq_is_newer(header.transaction_seq)) {
                warning("cfdp: busy, dropping metadata for txn %lu (not newer than %lu)\n", header.transaction_seq,
                        cfdp_txn_store.last_ground_seq);
                return;
            }
            override_transaction();
        }

        cfdp_transaction_t *new_txn = cfdp_alloc_transaction();
        if (new_txn == NULL) {
            warning("cfdp: alloc failed for new recv txn\n");
            cfdp_send_reject_fin(&header, &meta, CFDP_COND_CANCEL_REQ);
            return;
        }
        accept_ground_seq(header.transaction_seq);

        new_txn->transaction_id.entity_id = header.source_entity_id;
        new_txn->transaction_id.seq_num = header.transaction_seq;
        new_txn->dest_entity_id = header.dest_entity_id;
        new_txn->stream = RADIO_STREAM_UPLINK_CMD;
        new_txn->file_size = meta.file_length;
        new_txn->file_offset = 0;
        new_txn->state = CFDP_RECV_STATE_WAIT_EOF;
        new_txn->direction = CFDP_RECV;
        new_txn->reliable_mode = (header.transmission_mode == 0);
        new_txn->ack_retransmit_counter = 0;
        new_txn->nak_retransmit_counter = 0;
        new_txn->nak_buf.head = 0;
        new_txn->nak_buf.tail = 0;
        new_txn->nak_buf.size = 0;
        new_txn->source_filename = (cfdp_lv_t){.length = 0, .value = NULL};
        new_txn->dest_filename = (cfdp_lv_t){.length = 0, .value = NULL};
        new_txn->checksum_type = meta.checksum_type;
        new_txn->condition_code = CFDP_COND_NOERROR;
        new_txn->eof_acked = false;
        new_txn->file_data = cfdp_file_buff;

        start_timer(cfdp_mem.inactivity_timer_handle);

        txn = new_txn;
        info("recved: metadata pdu\n");
        return;
    }

    info("recved: pdu of type %d\n", dir_code);
    switch (dir_code) {
        case 0:
            handle_filedata_pdu(txn, pdu_data, pdu_data_sz, header.largefile, header.segment_metadata_field);
            break;
        case CFDP_DIR_EOF:
            handle_eof_pdu(txn, pdu_data, pdu_data_sz);
            break;
        case CFDP_DIR_FINISHED:
            handle_finished_pdu(txn, pdu_data, pdu_data_sz);
            break;
        case CFDP_DIR_ACK:
            handle_ack_pdu(txn, pdu_data, pdu_data_sz);
            break;
        case CFDP_DIR_METADATA:
            handle_metadata_pdu(txn, pdu_data, pdu_data_sz);
            break;
        case CFDP_DIR_NAK:
            handle_nak_pdu(txn, pdu_data, pdu_data_sz);
            break;
        default:
            warning("cfdp: unrecognized directive code: %x\n", dir_code);
            return;
    }
}

/* ---------- CFDP State Machines ---------- */

static bool wait_ack_start = 0;

cfdp_result_t cfdp_handle_send_state(cfdp_transaction_t *transaction) {
    switch (transaction->state) {
        case CFDP_SEND_STATE_METADATA_SEND:
            wait_ack_start = 0;
            if (cfdp_send_metadata(transaction) < 0) {
                return CFDP_RESULT_DOWNLINK_FULL;
            }
            transaction->state = CFDP_SEND_STATE_FILE_SEND;
            return CFDP_RESULT_IN_PROGRESS;
        case CFDP_SEND_STATE_FILE_SEND:
            wait_ack_start = 0;
            // Only move forward once a PDU is queued, so a full downlink queue just retries it on the next pass
            if (transaction->reliable_mode && transaction->nak_buf.size > 0) {
                if (cfdp_resend(transaction) < 0) {
                    return CFDP_RESULT_DOWNLINK_FULL;
                }
            } else if (transaction->file_offset < transaction->file_size) {
                uint32_t remaining = transaction->file_size - transaction->file_offset;
                uint32_t chunk_size = (remaining > SEGMENT_SIZE) ? SEGMENT_SIZE : remaining;
                info("file pdu size: %u\n", chunk_size);
                if (cfdp_send_filedata(transaction, transaction->file_offset, chunk_size) < 0) {
                    return CFDP_RESULT_DOWNLINK_FULL;
                }
                transaction->file_offset += chunk_size;
            } else {
                if (cfdp_send_eof(transaction) < 0) {
                    return CFDP_RESULT_DOWNLINK_FULL;
                }
                if (transaction->reliable_mode) {
                    transaction->state = CFDP_SEND_STATE_WAIT_ACK;
                    arm_retransmit(transaction);
                    transaction->ack_retransmit_counter = 0;
                } else {
                    transaction->state = CFDP_SEND_STATE_DONE;
                }
            }
            return CFDP_RESULT_IN_PROGRESS;
        case CFDP_SEND_STATE_WAIT_ACK:
            if (!wait_ack_start) {
                info("waiting for ack \n");
                wait_ack_start = 1;
            }
            return CFDP_RESULT_BLOCKED;
        case CFDP_SEND_STATE_WAIT_FIN:
            wait_ack_start = 0;
            if (transaction->reliable_mode && transaction->nak_buf.size > 0 && cfdp_resend(transaction) < 0) {
                return CFDP_RESULT_DOWNLINK_FULL;
            }
            return CFDP_RESULT_BLOCKED;
        case CFDP_SEND_STATE_DONE:
            wait_ack_start = 0;
            return CFDP_RESULT_COMPLETE;
        case CFDP_SEND_STATE_ERR:
            wait_ack_start = 0;
            return CFDP_RESULT_ERROR;

        default:
            wait_ack_start = 0;
            return CFDP_RESULT_ERROR;
    }
}

cfdp_result_t cfdp_handle_recv_state(cfdp_transaction_t *transaction) {
    switch (transaction->state) {
        case CFDP_RECV_STATE_MISSING_MD:
            return CFDP_RESULT_BLOCKED;
        case CFDP_RECV_STATE_WAIT_EOF:
            return CFDP_RESULT_BLOCKED;
        case CFDP_RECV_STATE_SEND_NAK:
            // An empty nak_buf has nothing to NAK; WAIT_RETRANSMIT then moves on to SEND_FIN
            if (transaction->nak_buf.size > 0 && cfdp_send_nak(transaction) < 0) {
                return CFDP_RESULT_DOWNLINK_FULL;
            }
            // if (transaction->nak_buf.size == 0) {
            transaction->state = CFDP_RECV_STATE_WAIT_RETRANSMIT;
            //}
            return CFDP_RESULT_IN_PROGRESS;
        case CFDP_RECV_STATE_WAIT_RETRANSMIT:
            if (transaction->nak_buf.size == 0) {
                disarm_retransmit(transaction);
                transaction->state = CFDP_RECV_STATE_SEND_FIN;
                return CFDP_RESULT_IN_PROGRESS; // send the FIN now, before reporting blocked lets the UHF task yield
            }
            return CFDP_RESULT_BLOCKED;
        case CFDP_RECV_STATE_SEND_FIN:
            {
                uint32_t computed = (transaction->file_data != NULL) ? cfdp_calculate_modular_checksum(transaction) : 0;
                if (transaction->checksum_type == 0 && computed != transaction->checksum) {
                    warning(
                        "cfdp: checksum mismatch; computed = 0x%08lx expected = "
                        "0x%08lx\n",
                        computed, transaction->checksum);
                    transaction->condition_code = CFDP_COND_FILE_CHECKSUM_FAIL;
                }
                if (cfdp_send_fin(transaction) < 0) {
                    return CFDP_RESULT_DOWNLINK_FULL;
                }
                transaction->state = CFDP_RECV_STATE_WAIT_FIN_ACK;
                arm_retransmit(transaction);
                transaction->ack_retransmit_counter = 0;

                return CFDP_RESULT_BLOCKED;
            }
        case CFDP_RECV_STATE_WAIT_FIN_ACK:
            return CFDP_RESULT_BLOCKED;
        case CFDP_RECV_STATE_DONE:
            return CFDP_RESULT_COMPLETE;
        case CFDP_RECV_STATE_ERR:
            return CFDP_RESULT_ERROR;
        default:
            return CFDP_RESULT_ERROR;
    }
}

cfdp_result_t cfdp_transact(cfdp_transaction_t *txn) {
    if (txn == NULL) {
        return CFDP_RESULT_INVALID_ARG;
    }

    cfdp_result_t result = CFDP_RESULT_ERROR;

    if (txn->direction == CFDP_SEND) {
        result = cfdp_handle_send_state(txn);
    } else {
        result = cfdp_handle_recv_state(txn);
    }

    return result;
}
