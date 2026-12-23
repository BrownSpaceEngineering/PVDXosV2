/**
 * cfdp_pdu.c
 *
 * PDU Serialization/Deserialization for CFDP Impl.
 *
 * Created: Unknown
 * Modified: May 10, 2026
 * Authors: Noah Shepard, Avinash Patel, Alexander Khosrowshahi
 */

#include "cfdp_pdu.h"

#include <string.h>

#include "cfdp_task.h"
#include "cfdp_utils.h"

void cfdp_data_view_clear_data(cfdp_data_view_t *view) {
    view->data = NULL;
    view->len = 0;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_header_parse(const uint8_t *raw, size_t len, cfdp_pdu_header_t *out) {
    if (raw == NULL || out == NULL)
        return -1;
    if (len < 4)
        return -1;

    out->version_number = (raw[0] >> 5) & 0x07;
    out->pdu_type = (raw[0] >> 4) & 0x01;
    out->direction = (raw[0] >> 3) & 0x01;
    out->transmission_mode = (raw[0] >> 2) & 0x01;
    out->crc = (raw[0] >> 1) & 0x01;
    out->largefile = raw[0] & 0x01;

    out->pdu_data_length = ((uint16_t)raw[1] << 8) | raw[2];

    out->segmentation_control = (raw[3] >> 7) & 0x01;
    // Lengths are encoded minus one, so they run 1-8. IDs and seq nums are held in a uint32_t, so longer ones are rejected
    // (and an 8 would wrap to 0 in the 3-bit entity_id_len)
    uint8_t id_len = ((raw[3] >> 4) & 0x07) + 1;
    out->segment_metadata_field = (raw[3] >> 3) & 0x01;
    uint8_t seq_len = (raw[3] & 0x07) + 1;
    if (id_len > 4 || seq_len > 4)
        return -1;
    out->entity_id_len = id_len;

    size_t header_len = 4 + id_len + seq_len + id_len;

    if (len < header_len)
        return -1;

    const uint8_t *pos = raw + 4;

    out->source_entity_id = 0;
    for (size_t i = 0; i < id_len; i++) {
        out->source_entity_id |= (uint32_t)pos[i] << (24 - i * 8);
    }
    pos += id_len;

    out->transaction_seq = 0;
    for (size_t i = 0; i < seq_len; i++) {
        out->transaction_seq |= (uint32_t)pos[i] << (24 - i * 8);
    }
    pos += seq_len;

    out->dest_entity_id = 0;
    for (size_t i = 0; i < id_len; i++) {
        out->dest_entity_id |= (uint32_t)pos[i] << (24 - i * 8);
    }

    return (int)header_len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_metadata_parse(const uint8_t *raw, size_t len, cfdp_pdu_metadata_t *out) {
    if (raw == NULL || out == NULL)
        return -1;
    if (len < 7)
        return -1;

    out->closure_req = (raw[0] >> 6) & 0x01;
    out->checksum_type = raw[0] & 0x0F;

    out->file_length = ((uint32_t)raw[1] << 24) | ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 8) | raw[4];

    uint8_t src_len = raw[5];
    if (len < 6 + (size_t)src_len + 1)
        return -1;
    out->source_id = (src_len > 0) ? raw[6] : 0;

    size_t dest_offset = 6 + src_len;
    uint8_t dest_len = raw[dest_offset];
    if (len < dest_offset + 1 + dest_len)
        return -1;
    out->dest_id = (dest_len > 0) ? raw[dest_offset + 1] : 0;

    size_t consumed = dest_offset + 1 + dest_len;
    if (len > consumed) {
        cfdp_view_init(&out->options, raw + consumed, len - consumed);
    } else {
        cfdp_view_init_empty(&out->options);
    }

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_filedata_parse(const uint8_t *raw, size_t len, bool large_file, bool has_segment_metadata, cfdp_pdu_filedata_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    size_t offset_size = large_file ? 8 : 4;
    const uint8_t *pos = raw;

    out->continue_state = 0;
    out->segment_metadata_length = 0;
    cfdp_view_init_empty(&out->segment_metadata);

    if (has_segment_metadata) {
        if (len < 1)
            return -1;

        out->continue_state = (pos[0] >> 6) & 0x03;
        out->segment_metadata_length = pos[0] & 0x3F;
        pos++;

        if (len < 1 + out->segment_metadata_length + offset_size)
            return -1;

        cfdp_view_init(&out->segment_metadata, pos, out->segment_metadata_length);
        pos += out->segment_metadata_length;
    } else {
        if (len < offset_size)
            return -1;
    }

    out->offset = 0;
    for (size_t i = 0; i < offset_size; i++) {
        out->offset = (out->offset << 8) | pos[i];
    }
    pos += offset_size;

    size_t header_size = pos - raw;
    if (len > header_size) {
        cfdp_view_init(&out->data, pos, len - header_size);
    } else {
        cfdp_view_init_empty(&out->data);
    }

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_eof_parse(const uint8_t *raw, size_t len, bool large_file, cfdp_pdu_eof_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    size_t filesize_len = large_file ? 8 : 4;
    size_t min_len = 1 + 4 + filesize_len;

    if (len < min_len)
        return -1;

    out->condition_code = (raw[0] >> 4) & 0x0F;

    out->checksum = ((uint32_t)raw[1] << 24) | ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 8) | raw[4];

    out->filesize = 0;
    for (size_t i = 0; i < filesize_len; i++) {
        out->filesize = (out->filesize << 8) | raw[5 + i];
    }

    cfdp_view_init_empty(&out->fault_entity_id);
    size_t tlv_offset = 5 + filesize_len;
    if (out->condition_code != CFDP_COND_NOERROR && len >= tlv_offset + 2) {
        uint8_t tlv_type = raw[tlv_offset];
        uint8_t tlv_len = raw[tlv_offset + 1];

        if (tlv_type == CFDP_TLV_ENTITY_ID && len >= tlv_offset + 2 + tlv_len) {
            cfdp_view_init(&out->fault_entity_id, raw + tlv_offset + 2, tlv_len);
        }
    }

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_finished_parse(const uint8_t *raw, size_t len, cfdp_pdu_finished_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    if (len < 1)
        return -2;

    out->condition_code = (raw[0] >> 4) & 0x0F;
    // 1 bit spare
    out->delivery_code = (raw[0] >> 2) & 0x01;
    out->file_status = raw[0] & 0x03;

    // filestore responses are optional
    cfdp_view_init_empty(&out->filestore_responses);
    size_t fault_entity_id_offset = 1;
    if (len > 1 && raw[1] == CFDP_TLV_FILESTORE_RESPONSE) {
        if (len < 3)
            return -3;
        uint8_t filestore_responses_len = raw[2];
        if (len < 3 + (size_t)filestore_responses_len)
            return -3;
        if (filestore_responses_len > 0) {
            cfdp_view_init(&out->filestore_responses, raw + 3, filestore_responses_len);
        }
        fault_entity_id_offset = 3 + filestore_responses_len;
    }

    // fault location
    cfdp_view_init_empty(&out->fault_entity_id);
    if (out->condition_code != CFDP_COND_NOERROR && out->condition_code != CFDP_COND_BAD_CHECKSUM) {
        if (len < fault_entity_id_offset + 2)
            return -4;

        uint8_t tlv_type = raw[fault_entity_id_offset];
        uint8_t tlv_len = raw[fault_entity_id_offset + 1];

        if (tlv_type != CFDP_TLV_ENTITY_ID)
            return -5;

        if (len < fault_entity_id_offset + 2 + tlv_len)
            return -6;

        cfdp_view_init(&out->fault_entity_id, raw + fault_entity_id_offset + 2, tlv_len);
    }

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_ack_parse(const uint8_t *raw, size_t len, cfdp_pdu_ack_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    if (len < 2)
        return -1;

    out->directive_code = (raw[0] >> 4) & 0x0F;
    out->directive_subtype_code = raw[0] & 0x0F;
    out->condition_code = (raw[1] >> 4) & 0x0F;
    out->transaction_status = (raw[1]) & 0x03;

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_segment_request_parse(const uint8_t *raw, size_t len, cfdp_pdu_segment_request_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    if (len < 8)
        return -1;

    out->start_offset = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) | ((uint32_t)raw[2] << 8) | raw[3];
    out->end_offset = ((uint32_t)raw[4] << 24) | ((uint32_t)raw[5] << 16) | ((uint32_t)raw[6] << 8) | raw[7];

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_nak_parse(const uint8_t *raw, size_t len, cfdp_pdu_nak_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    if (len < 8)
        return -1;

    out->start_of_scope = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) | ((uint32_t)raw[2] << 8) | raw[3];
    out->end_of_scope = ((uint32_t)raw[4] << 24) | ((uint32_t)raw[5] << 16) | ((uint32_t)raw[6] << 8) | raw[7];

    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_prompt_parse(const uint8_t *raw, size_t len, cfdp_pdu_prompt_t *out) {
    if (raw == NULL || out == NULL)
        return -1;
    if (len < 1)
        return -1;

    out->response_required = (raw[0] >> 7) & 0b1;
    return (int)len;
}

// Returns -1 on error, bytes parsed on success
int cfdp_pdu_keep_alive_parse(const uint8_t *raw, size_t len, cfdp_pdu_keep_alive_t *out) {
    if (raw == NULL || out == NULL)
        return -1;

    if (len < 4)
        return -1;

    out->progress = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) | ((uint32_t)raw[2] << 8) | raw[3];

    return (int)len;
}

int cfdp_prepare_pdu_header(uint8_t *buff, cfdp_transaction_t *transaction, uint16_t pdu_len, cfdp_pdu_type_t pdu_type) {
    if (buff == NULL || transaction == NULL || pdu_len == 0)
        return -1;

    uint8_t direction = (transaction->direction == CFDP_SEND) ? 0 : 1;
    uint8_t mode = (transaction->reliable_mode) ? 0 : 1;
    uint8_t crc_present = 0;
    uint8_t large_file = 0;

    buff[0] = (0b001 << 5) | ((pdu_type & 0b1) << 4) | (direction << 3) | (mode << 2) | (crc_present << 1) | large_file;

    uint16_to_big_endian(pdu_len, buff + 1);

    uint8_t has_segment_metadata = 0;
    buff[3] = 0b00110011 | (has_segment_metadata << 3);

    uint32_to_big_endian(transaction->transaction_id.entity_id, buff + 4);
    uint32_to_big_endian(transaction->transaction_id.seq_num, buff + 8);
    uint32_to_big_endian(transaction->dest_entity_id, buff + 12);

    return 16;
}

int cfdp_send_metadata(cfdp_transaction_t *transaction) {
    if (transaction == NULL)
        return 0;

    size_t source_filename_length = transaction->source_filename.length;
    size_t dest_filename_length = transaction->dest_filename.length;
    size_t metadata_size = 7 + source_filename_length + dest_filename_length;
    size_t pdu_data_length = metadata_size + 1;

    uint8_t buff[pdu_data_length + 16];
    cfdp_prepare_pdu_header(buff, transaction, (uint16_t)pdu_data_length, CFDP_FILE_DIRECTIVE);

    uint8_t *metadata_buff = buff + 16;

    metadata_buff[0] = CFDP_DIR_METADATA;

    metadata_buff[1] = 0;

    uint8_t req_closure = (transaction->reliable_mode) ? 0 : REQ_CLOSURE;
    metadata_buff[1] |= (req_closure << 6);
    metadata_buff[1] |= CHECKSUM_TYPE;

    uint32_to_big_endian(transaction->file_size, metadata_buff + 2);

    metadata_buff[6] = source_filename_length;
    for (size_t i = 0; i < source_filename_length; i++) {
        metadata_buff[7 + i] = (transaction->source_filename.value)[i];
    }

    metadata_buff[7 + source_filename_length] = (dest_filename_length);
    for (size_t i = 0; i < dest_filename_length; i++) {
        metadata_buff[8 + i + source_filename_length] = (transaction->dest_filename.value)[i];
    }

    if (cfdp_send(buff, pdu_data_length + 16, transaction->stream)) {
        return -1;
    }
    info("cfdp: sending metadata\n");
    return 0;
}

int cfdp_send_filedata(cfdp_transaction_t *transaction, uint32_t offset, uint32_t size) {
    if (transaction == NULL)
        return -1;

    uint8_t buff[20 + size];
    cfdp_prepare_pdu_header(buff, transaction, 4 + size, CFDP_FILE_DATA);

    uint8_t *filedata_buff = buff + 16;

    uint32_to_big_endian(offset, filedata_buff);

    if (!cfdp_read_file(transaction, offset, filedata_buff + 4, size)) {
        warning("cfdp: failed to read file bytes %lu to %lu\n", offset, offset + size);
        return -1;
    }

    if (cfdp_send(buff, 20 + size, transaction->stream)) {
        return -1;
    }
    info("cfdp: sending filedata\n");

    // Only bytes straight after those already summed are added, so a resent segment isn't counted twice
    if (offset == transaction->checksum_offset) {
        transaction->checksum = cfdp_checksum_add(transaction->checksum, offset, filedata_buff + 4, size);
        transaction->checksum_offset += size;
    }

    return size;
}

/**
 * cfdp_send_nak
 *
 * Builds and transmits a NAK PDU listing every segment gap currently in the
 * transaction's nak_buf. Does NOT pop the buffer — gaps stay tracked until the
 * sender retransmits and the caller clears them on receipt.
 *
 * NOTE: this needs to be reworked so that we don't exceed a nak of our transaction frame. For this purpose, NAK should not boock
 */
int cfdp_send_nak(cfdp_transaction_t *transaction) {
    if (transaction == NULL || transaction->nak_buf.size == 0) {
        return -1;
    }

    uint32_t n = transaction->nak_buf.size;
    // NAK payload: 1 (directive code) + 4 (start_of_scope) + 4 (end_of_scope) + 8*n (segment requests)
    size_t nak_data_size = 9 + (8 * n);
    uint8_t buff[16 + nak_data_size];

    cfdp_prepare_pdu_header(buff, transaction, (uint16_t)nak_data_size, CFDP_FILE_DIRECTIVE);

    uint8_t *nak_buff = buff + 16;
    nak_buff[0] = CFDP_DIR_NAK; // directive code

    uint32_t start_scope = transaction->file_size;
    uint32_t end_scope = 0;

    // Iterate the ring buffer without popping — read segments in tail→head order
    for (uint32_t i = 0; i < n; i++) {
        cfdp_pdu_segment_request_t seg = transaction->nak_buf.segments[(transaction->nak_buf.tail + i) % CFDP_MAX_SEGMENT_REQUESTS];
        uint32_to_big_endian(seg.start_offset, nak_buff + 9 + (i * 8));
        uint32_to_big_endian(seg.end_offset, nak_buff + 13 + (i * 8));
        if (seg.start_offset < start_scope) {
            start_scope = seg.start_offset;
        }
        if (seg.end_offset > end_scope) {
            end_scope = seg.end_offset;
        }
    }

    uint32_to_big_endian(start_scope, nak_buff + 1); // start_of_scope: beginning of file
    uint32_to_big_endian(end_scope, nak_buff + 5);   // end_of_scope: full file extent

    if (cfdp_send(buff, 16 + nak_data_size, RADIO_STREAM_CFDP_REPLY)) {
        return -1;
    }
    info("cfdp: sending nak\n");
    return nak_data_size;
}

int cfdp_send_metadata_nak(cfdp_pdu_header_t *header) {
    if (header == NULL) {
        return -1;
    }

    uint8_t buff[33] = {0};

    uint8_t direction = 0b1;
    uint8_t mode = header->transmission_mode;
    uint8_t crc_present = 0; // we never append a PDU CRC
    uint8_t large_file = header->largefile;

    buff[0] = (0b001 << 5) | (direction << 3) | (mode << 2) | (crc_present << 1) | large_file | 0b0;

    uint16_to_big_endian(sizeof(buff) - 16, buff + 1); // everything after the 16-byte header

    uint8_t has_segment_metadata = header->segment_metadata_field;
    buff[3] = 0b00110011 | ((has_segment_metadata & 0x1) << 3); // fix :(

    uint32_to_big_endian(header->source_entity_id, buff + 4);
    uint32_to_big_endian(header->transaction_seq, buff + 8);
    uint32_to_big_endian(header->dest_entity_id, buff + 12);

    buff[16] = CFDP_DIR_NAK;

    // Entire NAK PDU is 0

    if (cfdp_send(buff, 33, RADIO_STREAM_CFDP_REPLY)) {
        return -1;
    }
    info("cfdp: sending metadata nak\n");

    return 33;
}

/**
 * cfdp_send_fin
 *
 * Builds and transmits a Finished PDU (directive code 0x05).
 * Used by the receive side in reliable mode to tell the sender that
 * the complete file has been received and the checksum passed.
 *
 * Finished PDU data field (BB Pg. 80-81):
 *   byte 0 : directive code (0x05)
 *   byte 1 : condition_code[7:4] | spare[3] | delivery_code[2] | file_status[1:0]
 *
 * We always send: condition = NO_ERROR, delivery_code = 0 (complete), file_status = 0b00.
 * No filestore-response or fault-location TLVs are appended.
 */
int cfdp_send_fin(cfdp_transaction_t *transaction) {
    if (transaction == NULL)
        return -1;

    uint32_t buff_sz = 20;

    if (transaction->condition_code != CFDP_COND_NOERROR) {
        buff_sz += 6;
    }

    info("cfdp: txn cond: %d\n", transaction->condition_code);

    // pdu_data_length: 1 (directive) + 1 (flags) + 2 (filestore TLV header, always) + (?error) 6 (fault location TLV)
    uint8_t buff[buff_sz];
    cfdp_prepare_pdu_header(buff, transaction, buff_sz - 16, CFDP_FILE_DIRECTIVE);

    uint8_t *fin_buff = buff + 16;
    fin_buff[0] = CFDP_DIR_FINISHED;

    // A receiver has the whole file once there is nothing left to NAK and data reached the end; the delivery code says
    // only that (CCSDS 727.0-B), a checksum failure goes in the condition code. A sender takes it from the receiver's FIN
    if (transaction->direction == CFDP_RECV) {
        transaction->delivery_complete = transaction->nak_buf.size == 0 && transaction->file_offset >= transaction->file_size;
    }
    uint8_t del_code = (transaction->delivery_complete) ? 0 : 1;
    fin_buff[1] = (transaction->condition_code << 4) | (del_code << 2) | (0x0);

    fin_buff[2] = CFDP_TLV_FILESTORE_RESPONSE;
    fin_buff[3] = 0x00;

    if (transaction->condition_code != CFDP_COND_NOERROR) {
        fin_buff[4] = CFDP_TLV_ENTITY_ID;
        fin_buff[5] = 0x04;
        uint32_to_big_endian(ENTITY_ID_SPACECRAFT, fin_buff + 6);
    }

    if (cfdp_send(buff, buff_sz, RADIO_STREAM_CFDP_REPLY)) {
        return -1;
    }
    info("cfdp: sending fin\n");
    return 0;
}

int cfdp_send_reject_fin(const cfdp_pdu_header_t *header, const cfdp_pdu_metadata_t *meta, uint8_t condition_code) {
    if (header == NULL) {
        return -1;
    }

    uint8_t buff[TXN_FRAME] = {0};

    uint8_t direction = 0b1;
    uint8_t mode = header->transmission_mode;
    uint8_t crc_present = 0; // we never append a PDU CRC
    uint8_t large_file = header->largefile;

    buff[0] = (0b001 << 5) | (direction << 3) | (mode << 2) | (crc_present << 1) | large_file | 0b0;

    buff[3] = 0b00110011; // 4-byte entity IDs and seq num; seg ctrl and seg metadata are 0 for directives

    uint32_to_big_endian(header->source_entity_id, buff + 4);
    uint32_to_big_endian(header->transaction_seq, buff + 8);
    uint32_to_big_endian(header->dest_entity_id, buff + 12);

    buff[16] = CFDP_DIR_FINISHED;

    // deal with filestore responses
    uint32_t fin_size = 1;

    if (meta != NULL && meta->options.len > 0) {
        const uint8_t *pos = meta->options.data;
        while (true) {
            cfdp_tlv_t tlv;

            if (!cfdp_tlv_next(&pos, meta->options.data + meta->options.len, &tlv)) {
                break;
            }

            if (tlv.type == CFDP_TLV_FILESTORE_REQUEST) {
                // file name LVs must fit inside the TLV, or the copies below overrun buff
                if (tlv.length < 2 || 2 + tlv.value[1] > tlv.length) {
                    warning("cfdp: malformed filestore request, skipping\n");
                    continue;
                }
                uint8_t fs_action = (tlv.value[0] >> 4) & 0x0F;
                if (fs_action == 0b0010 || fs_action == 0b0011 || fs_action == 0b0100) {
                    if (3 + tlv.value[1] > tlv.length || 3 + tlv.value[1] + tlv.value[2 + tlv.value[1]] > tlv.length) {
                        warning("cfdp: malformed filestore request, skipping\n");
                        continue;
                    }
                }

                if (17 + fin_size + tlv.length + 6 + 2 >= TXN_FRAME) {
                    warning("cfdp: unable to process all filestore requests\n");
                    break;
                }
                buff[17 + fin_size] = 0x01;

                condition_code = CFDP_COND_FILESTORE_REJECT;
                uint8_t action_code = (tlv.value[0] >> 4) & 0x0F;

                uint8_t *filestore_resp_size = buff + 18 + fin_size;

                // get first file name
                buff[19 + fin_size] = tlv.value[0] | 0b1111;

                uint8_t file_name_len = tlv.value[1];
                buff[20 + fin_size] = file_name_len;

                for (uint8_t i = 0; i < file_name_len; i++) {
                    buff[21 + fin_size + i] = tlv.value[2 + i];
                }

                fin_size += file_name_len + 4;
                *filestore_resp_size = 2 + file_name_len;

                if (action_code == 0b0010 || action_code == 0b0011 || action_code == 0b0100) {
                    uint8_t sec_file_name_len = tlv.value[2 + file_name_len];

                    buff[17 + fin_size] = sec_file_name_len;

                    for (uint8_t i = 0; i < sec_file_name_len; i++) {
                        buff[18 + fin_size + i] = tlv.value[3 + file_name_len + i];
                    }
                    fin_size += 1 + sec_file_name_len;
                    *filestore_resp_size += 1 + sec_file_name_len;
                }
            }
        }
    }

    buff[17] = (condition_code << 4) | (0b0111); // only apply condition code now since it may change.

    // deal with fault location (spacecraft_entity_id)

    if (condition_code != CFDP_COND_BAD_CHECKSUM) {
        buff[17 + fin_size] = CFDP_TLV_ENTITY_ID;
        buff[18 + fin_size] = 0x04;
        uint32_to_big_endian(ENTITY_ID_SPACECRAFT, buff + 19 + fin_size);

        fin_size += 6;
    }

    uint16_to_big_endian(fin_size + 1, buff + 1);

    if (cfdp_send(buff, 17 + fin_size, RADIO_STREAM_CFDP_REPLY)) {
        return -1;
    }
    info("cfdp: sending reject fin\n");

    return 0;
}

int cfdp_send_ack(cfdp_transaction_t *transaction, uint8_t acked_directive_code, uint8_t directive_subtype_code, uint8_t condition_code,
                  uint8_t transaction_status) {
    if (transaction == NULL)
        return -1;

    // pdu_data_length: 1 (directive code) + 2 (ACK parameters)
    uint8_t buff[19];
    cfdp_prepare_pdu_header(buff, transaction, 3, CFDP_FILE_DIRECTIVE);

    uint8_t *ack_buff = buff + 16;
    ack_buff[0] = CFDP_DIR_ACK;
    ack_buff[1] = ((acked_directive_code & 0x0F) << 4) | (directive_subtype_code & 0x0F);
    ack_buff[2] = ((condition_code & 0x0F) << 4) | (transaction_status & 0x03);

    if (cfdp_send(buff, 19, RADIO_STREAM_CFDP_REPLY)) {
        return -1;
    }
    info("cfdp: sending ack\n");
    return 0;
}

int cfdp_send_stale_ack(const cfdp_pdu_header_t *header, uint8_t condition_code) {
    if (header == NULL)
        return -1;

    uint8_t buff[19];

    buff[0] = 0b00100000 | ((header->transmission_mode & 0b1) << 2) | (header->largefile & 0b1); // no PDU CRC
    // Version 1 (001)) : 1, Towards Reciever (0) : 1, Transmission Mode (0/1) : 1, CRC (0) : 1, Large File (0/1) : 1.

    uint16_to_big_endian(0x3, &buff[1]); // dir code: 1 byte + pdu len: 2 bytes

    // we push entity IDs/txn seq size to 4 bytes.

    buff[3] = ((header->segmentation_control & 0b1) << 7) | ((0b011) << 4) | ((header->segment_metadata_field & 0b1) << 3) | (0b011);
    // Segmentation Control (0/1), Entity ID len (3), Segment Metadata present (0/1), Txn Seq Len (3);

    uint32_to_big_endian(header->source_entity_id, &buff[4]);
    uint32_to_big_endian(header->transaction_seq, &buff[8]);
    uint32_to_big_endian(header->dest_entity_id, &buff[12]);

    buff[16] = CFDP_DIR_ACK;
    buff[17] = ((CFDP_DIR_FINISHED & 0xF) << 4) | (0b0001);

    buff[18] = ((condition_code & 0xF) << 4) | 0b10;
    // Condition Code : 4, Spare : 2, Transaction Status (terminated): 2

    if (cfdp_send(buff, 19, RADIO_STREAM_CFDP_REPLY)) {
        return -1;
    }

    return 0;
}

// Checksum of the file data sent so far, which is what the EOF's file size (file_offset) covers. It's normally built up
// while sending (see cfdp_send_filedata); the file is only read again if that sum doesn't cover exactly those bytes
static uint32_t cfdp_eof_checksum(cfdp_transaction_t *transaction) {
    if (transaction->checksum_offset != transaction->file_offset) {
        uint32_t checksum;
        if (cfdp_file_checksum(transaction, transaction->file_offset, &checksum)) {
            transaction->checksum = checksum;
            transaction->checksum_offset = transaction->file_offset;
        } else {
            warning("cfdp: failed to read file for EOF checksum; sending a partial one\n");
        }
    }
    return transaction->checksum;
}

int cfdp_send_eof(cfdp_transaction_t *transaction) {
    size_t fault_location_size = 0;
    if (transaction->condition_code != CFDP_COND_NOERROR) {
        fault_location_size = 6;
    }
    // pdu_data_length: 1 (directive) + 1 (condition/spare) + 4 (checksum) + 4 (filesize) + optional fault TLV
    size_t pdu_data_length = 10 + fault_location_size;
    uint8_t buff[16 + pdu_data_length];

    cfdp_prepare_pdu_header(buff, transaction, (uint16_t)pdu_data_length, CFDP_FILE_DIRECTIVE);

    uint8_t *eof_buff = buff + 16;

    // Directive code must be the first byte of the PDU data field (BB Table 5-4, Pg. 78)
    eof_buff[0] = CFDP_DIR_EOF;
    eof_buff[1] = (transaction->condition_code & 0xF) << 4;
    uint32_to_big_endian(cfdp_eof_checksum(transaction), eof_buff + 2);
    uint32_to_big_endian(transaction->file_offset, eof_buff + 6);

    // We're making all entity IDs 4 Bytes, but we still have to encode TLV Format
    if (transaction->condition_code != CFDP_COND_NOERROR) {
        eof_buff[10] = 0x06;
        eof_buff[11] = 0x04;
        uint32_to_big_endian(transaction->transaction_id.entity_id, eof_buff + 12);
    }
    if (cfdp_send(buff, 16 + pdu_data_length, transaction->stream)) {
        return -1;
    }
    info("cfdp: sending eof\n");
    return 0;
}

/**
 * cfdp_resend
 *
 * Resends every segment in the transaction's nak_buf. A segment is only trimmed once its file data is queued, so if the
 * downlink queue fills up nothing is lost: this returns -1 and the rest is resent on the next call.
 */
int cfdp_resend(cfdp_transaction_t *transaction) {
    cfdp_nak_buf_t *nak_buf = &transaction->nak_buf;

    while (nak_buf->size > 0) {
        cfdp_pdu_segment_request_t *seg = &nak_buf->segments[nak_buf->tail];

        if (seg->end_offset <= seg->start_offset) {
            cfdp_nak_buf_pop(nak_buf);
            continue;
        }

        uint32_t remaining = seg->end_offset - seg->start_offset;
        uint32_t chunk_size = (remaining > SEGMENT_SIZE) ? SEGMENT_SIZE : remaining;

        if (cfdp_send_filedata(transaction, seg->start_offset, chunk_size) < 0) {
            return -1;
        }

        seg->start_offset += chunk_size;
    }
    return 0;
}
