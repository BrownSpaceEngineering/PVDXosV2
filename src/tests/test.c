
#include "tests/test.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "boot_record.h"
#include "ccsds/ccsds.h"
#include "ccsds/spp.h"
#include "ccsds/uslp.h"
#include "cfdp/cfdp_pdu.h"
#include "cfdp/cfdp_task.h"
#include "cfdp/cfdp_utils.h"
#include "cfdp/uplink_commands.h"
#include "cfdp/uplink_parse.h"
#include "checks/device_checks.h"
#include "drivers/pmb/adg734.h"
#include "drivers/pmb/ina226.h"
#include "drivers/pmb/mcp23017.h"
#include "drivers/pmb/pmb_i2c.h"
#include "drivers/pmb/pvd_dac.h"
#include "drivers/watchdog/watchdog_driver.h"
#include "logging.h"
#include "os_delay.h"
#include "states.h"
#include "tasks/perovskite/perovskite_task.h"
#include "telemetry/telemetry.h"
#include "tests/test_jpeg.h"
#include "tests/test_pusp.h"
#include "tests/test_sband.h"

// GROUND_CALLSIGN's 6 characters, to start an uplink with
#define GROUND_CALLSIGN_BYTES                                                                                                  \
    GROUND_CALLSIGN[0], GROUND_CALLSIGN[1], GROUND_CALLSIGN[2], GROUND_CALLSIGN[3], GROUND_CALLSIGN[4], GROUND_CALLSIGN[5]

// src/Makefile only compiles src/tests into `make test` builds. The UNITTEST guard stays as a backstop, since the tests
// use hooks (test_mem, uslp_test_last_frame) that only unit test builds have. Which tests run is chosen in tests_run();
// the linker drops the rest.
#ifdef UNITTEST

int tests_passed = 0;
int tests_total = 0;

uint8_t test_mem[512];

void test_spp(void);
void test_matrix_product(void);
void test_cfdp(void);
void test_uslp(void);
void test_telemetry_downlink(void);
void test_telemetry_setters(void);
void test_error_log(void);
void test_uplink_parse(void);
void test_float(void);
    #ifdef TEST_MRAM
void test_mram(void);
    #endif
void test_pmb(void);
void test_perovskite_flags(void);
void test_states_power(void);
    #ifdef TEST_STATES
void test_states_transitions(void);
    #endif

void tests_run(void) {
    #ifdef TEST_SPP
    test_spp();
    #endif
    #ifdef TEST_CFDP
    test_cfdp();
    #endif
    #ifdef TEST_USLP
    test_uslp();
    #endif
    #ifdef TEST_PMB
    test_perovskite_flags();
    test_pmb();
    #endif
    #ifdef TEST_FLOAT
    test_float();
    #endif
    #ifdef TEST_MRAM
    test_mram(); // Destructive hardware test (saves and restores its MRAM range); only with TESTS=mram
    #endif
    #ifdef TEST_TELEMETRY
    test_telemetry_downlink();
    test_telemetry_setters();
    test_error_log();
    #endif
    #ifdef TEST_UPLINK
    test_uplink_parse();
    #endif
    #ifdef TEST_PUSP
    test_pusp();
    #endif
    #ifdef TEST_STATES
    test_states_power();
    test_states_transitions();
    #endif
    #ifdef TEST_SBAND
    test_sband();
    #endif
    #ifdef TEST_JPEG
    test_jpeg();
    #endif
    test_log("test results: %d/%d passed", tests_passed, tests_total);
}

void test_spp(void) {
    spp_packet_t packet = spp_packet_create_header_only(0xBB, 0, 1, 0b10, 0b0011111111111111, 0xAA);
    test_log("----- testing spp -----\n");
    test_log("spp packet test:\n");
    test_log("header size: %d\n", sizeof(packet.header));
    test_log("full packet size (max w/ internal buffer): %d\n", sizeof(packet));

    test_log("apid: %x\n", packet.header.application_process_id);
    PVDX_ASSERT_MSG(packet.header.application_process_id == 0xBB, "apid\n");

    test_log("secondary_header_flag: %x\n", packet.header.secondary_header_flag);
    PVDX_ASSERT_MSG(packet.header.secondary_header_flag == 0, "secondary_header_flag\n");

    test_log("packet_type: %x\n", packet.header.packet_type);
    PVDX_ASSERT_MSG(packet.header.packet_type == 1, "packet_type\n");

    test_log("sequence_flags: %x\n", packet.header.sequence_flags);
    PVDX_ASSERT_MSG(packet.header.sequence_flags == 0b10, "sequence_flags\n");

    test_log("packet_seq_count_or_name: %x\n", packet.header.sequence_count);
    PVDX_ASSERT_MSG(packet.header.sequence_count == 0b0011111111111111, "packet_seq_count_or_name\n");

    test_log("data_length: %x\n", packet.header.data_length);
    PVDX_ASSERT_MSG(packet.header.data_length == 0xAA, "data_length");

    // Packets below were generated with Python's struct module, independently of spp.c.
    // Each assert costs RAM in the test image, so data contents are covered by checking that view.data
    // points to the right place in the (unchanged) input, rather than by comparing bytes

    // Telemetry, APID 0x123, unsegmented, count 0x2A, with a secondary header (timestamp 0x01020304,
    // boot_timestamp 0x0A0B0C0D, callsign "BSEBSE") and 3 bytes of user data. Every integer byte is distinct,
    // so a swapped or shifted field shows up clearly
    uint8_t with_sec[] = {0x09, 0x23, 0xC0, 0x2A, 0x00, 0x10, 0x01, 0x02, 0x03, 0x04, 0x0A, 0x0B,
                          0x0C, 0x0D, 0x42, 0x53, 0x45, 0x42, 0x53, 0x45, 0xAA, 0xBB, 0xCC};
    spp_packet_view_t view;
    bool err;

    test_log("spp parse tests:\n");
    err = spp_packet_parse(&view, with_sec, sizeof(with_sec));
    PVDX_ASSERT_MSG(!err, "with_sec parse\n");
    PVDX_ASSERT_MSG(view.header.version_number == SPP_VERSION_NUMBER, "with_sec version\n");
    PVDX_ASSERT_MSG(view.header.packet_type == SPP_PACKET_TYPE_REPORTING, "with_sec type\n");
    PVDX_ASSERT_MSG(view.header.secondary_header_flag == SPP_SECONDARY_HEADER_PRESENT, "with_sec sec flag\n");
    PVDX_ASSERT_MSG(view.header.application_process_id == 0x123, "with_sec apid\n");
    PVDX_ASSERT_MSG(view.header.sequence_flags == SPP_SEQ_FLAG_UNSEGMENTED_DATA, "with_sec seq flags\n");
    PVDX_ASSERT_MSG(view.header.sequence_count == 0x2A, "with_sec seq count\n");
    PVDX_ASSERT_MSG(view.header.data_length == sizeof(with_sec) - SPP_PRIMARY_HEADER_SIZE - 1, "with_sec data_length\n");
    PVDX_ASSERT_MSG(view.secondary_header.timestamp == 0x01020304, "with_sec timestamp\n");
    PVDX_ASSERT_MSG(view.secondary_header.boot_timestamp == 0x0A0B0C0D, "with_sec boot_timestamp\n");
    PVDX_ASSERT_MSG(memcmp(view.secondary_header.callsign, "BSEBSE", SPP_SECONDARY_HEADER_CALLSIGN_SIZE) == 0, "with_sec callsign\n");
    PVDX_ASSERT_MSG(view.data == &with_sec[SPP_PRIMARY_HEADER_SIZE + SPP_SECONDARY_HEADER_SIZE], "with_sec data\n");

    // Telecommand, APID 0x7FE, first segment, max count 0x3FFF, no secondary header, 2 bytes of user data
    uint8_t no_sec[] = {0x17, 0xFE, 0x7F, 0xFF, 0x00, 0x01, 0x11, 0x22};
    view.secondary_header.timestamp = 0xFFFFFFFF; // left over from a previous parse, must be cleared
    err = spp_packet_parse(&view, no_sec, sizeof(no_sec));
    PVDX_ASSERT_MSG(!err, "no_sec parse\n");
    PVDX_ASSERT_MSG(view.header.packet_type == SPP_PACKET_TYPE_REQUESTING, "no_sec type\n");
    PVDX_ASSERT_MSG(view.header.secondary_header_flag == SPP_SECONDARY_HEADER_NOT_PRESENT, "no_sec sec flag\n");
    PVDX_ASSERT_MSG(view.header.application_process_id == 0x7FE, "no_sec apid\n");
    PVDX_ASSERT_MSG(view.header.sequence_flags == SPP_SEQ_FLAG_FIRST_SEGMENT_OF_DATA, "no_sec seq flags\n");
    PVDX_ASSERT_MSG(view.header.sequence_count == 0x3FFF, "no_sec seq count\n");
    PVDX_ASSERT_MSG(view.secondary_header.timestamp == 0, "no_sec secondary header zeroed\n");
    PVDX_ASSERT_MSG(view.data == &no_sec[SPP_PRIMARY_HEADER_SIZE], "no_sec data\n");

    // APID 1, a secondary header with high bits set (timestamp 0xFFFFFFFF, boot_timestamp 0x80000001,
    // callsign "ABCDEF") and no user data
    uint8_t sec_only[] = {0x08, 0x01, 0xC0, 0x00, 0x00, 0x0D, 0xFF, 0xFF, 0xFF, 0xFF,
                          0x80, 0x00, 0x00, 0x01, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46};
    err = spp_packet_parse(&view, sec_only, sizeof(sec_only));
    PVDX_ASSERT_MSG(!err && view.secondary_header.timestamp == 0xFFFFFFFF && view.secondary_header.boot_timestamp == 0x80000001 &&
                        memcmp(view.secondary_header.callsign, "ABCDEF", SPP_SECONDARY_HEADER_CALLSIGN_SIZE) == 0,
                    "sec_only secondary header\n");
    PVDX_ASSERT_MSG(view.data == &sec_only[sizeof(sec_only)], "sec_only data\n");

    // Telecommand: the same octets as with_sec, but the 4 after the timestamp are the password, not boot_timestamp
    uint8_t tc_sec[sizeof(with_sec)];
    memcpy(tc_sec, with_sec, sizeof(with_sec));
    tc_sec[0] |= 0x10;
    err = spp_packet_parse(&view, tc_sec, sizeof(tc_sec));
    PVDX_ASSERT_MSG(!err && view.secondary_header.timestamp == 0x01020304 && view.secondary_header.boot_timestamp == 0 &&
                        memcmp(view.secondary_header.password, &with_sec[10], SPP_SECONDARY_HEADER_PASSWORD_SIZE) == 0 &&
                        memcmp(view.secondary_header.callsign, "BSEBSE", SPP_SECONDARY_HEADER_CALLSIGN_SIZE) == 0,
                    "tc_sec secondary header\n");

    // Serializing what was parsed gives back the same octets, for both layouts
    uint8_t out[sizeof(with_sec)];
    size_t out_len = 0;
    err = spp_packet_serialize(&view.header, &view.secondary_header, view.data, 3, out, sizeof(out), &out_len);
    PVDX_ASSERT_MSG(!err && out_len == sizeof(tc_sec) && memcmp(out, tc_sec, sizeof(tc_sec)) == 0, "telecommand round trip\n");
    err = spp_packet_parse(&view, with_sec, sizeof(with_sec)) ||
        spp_packet_serialize(&view.header, &view.secondary_header, view.data, 3, out, sizeof(out), &out_len);
    PVDX_ASSERT_MSG(!err && out_len == sizeof(with_sec) && memcmp(out, with_sec, sizeof(with_sec)) == 0, "telemetry round trip\n");

    // Bytes after the end given by the packet data length field are ignored
    uint8_t padded[sizeof(with_sec) + 4] = {0};
    memcpy(padded, with_sec, sizeof(with_sec));
    PVDX_ASSERT_MSG(!spp_packet_parse(&view, padded, sizeof(padded)), "trailing bytes accepted\n");

    test_log("spp parse rejection tests:\n");
    PVDX_ASSERT_MSG(spp_packet_parse(&view, with_sec, sizeof(with_sec) - 1), "shorter than data length\n");
    PVDX_ASSERT_MSG(spp_packet_parse(&view, with_sec, SPP_PRIMARY_HEADER_SIZE - 1), "shorter than primary header\n");
    PVDX_ASSERT_MSG(spp_packet_parse(NULL, with_sec, sizeof(with_sec)) && spp_packet_parse(&view, NULL, sizeof(with_sec)), "NULL args\n");

    // Secondary header flag is set, but the packet data field is one octet short of a full secondary header
    uint8_t short_sec[] = {0x08, 0x01, 0xC0, 0x00, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x01,
                           0x00, 0x00, 0x00, 0x02, 0x41, 0x42, 0x43, 0x44, 0x45};
    PVDX_ASSERT_MSG(spp_packet_parse(&view, short_sec, sizeof(short_sec)), "too short for secondary header\n");

    with_sec[0] |= 0x20; // version number 001
    PVDX_ASSERT_MSG(spp_packet_parse(&view, with_sec, sizeof(with_sec)), "wrong version number\n");
}

void test_cfdp(void) {
    test_log("----- testing cfdp -----\n");

    test_log("cfdp header parse test:\n");
    uint8_t raw_header[] = {0x20, 0x00, 0x0A, 0x00, 0x01, 0x05, 0x02};
    cfdp_pdu_header_t header;
    int ret = cfdp_pdu_header_parse(raw_header, sizeof(raw_header), &header);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 7 && "header parse return");

    test_log("version_number: %d\n", header.version_number);
    PVDX_ASSERT(header.version_number == CFDP_VERSION_NUMBER && "version_number");

    test_log("pdu_type: %d\n", header.pdu_type);
    PVDX_ASSERT(header.pdu_type == CFDP_PDU_TYPE_DIRECTIVE && "pdu_type");

    test_log("pdu_data_length: %d\n", header.pdu_data_length);
    PVDX_ASSERT(header.pdu_data_length == 10 && "pdu_data_length");

    test_log("entity_id_len: %d\n", header.entity_id_len);
    PVDX_ASSERT(header.entity_id_len == 1 && "entity_id_len");

    // 8-byte entity IDs don't fit in a uint32_t (and used to wrap the 3-bit length to 0)
    uint8_t raw_header_id8[4 + 8 + 1 + 8] = {0x20, 0x00, 0x00, 0x70};
    PVDX_ASSERT(cfdp_pdu_header_parse(raw_header_id8, sizeof(raw_header_id8), &header) < 0 && "8-byte entity id rejected");

    test_log("cfdp header parse error (too short) test:\n");
    ret = cfdp_pdu_header_parse(raw_header, 3, &header);
    PVDX_ASSERT(ret == -1 && "header parse too short");

    test_log("cfdp metadata parse test:\n");
    uint8_t raw_metadata[] = {0x40, 0x00, 0x00, 0x01, 0x00, 0x01, 0x0A, 0x01, 0x0B};
    cfdp_pdu_metadata_t metadata;
    ret = cfdp_pdu_metadata_parse(raw_metadata, sizeof(raw_metadata), &metadata);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 9 && "metadata parse return");

    test_log("closure_req: %d\n", metadata.closure_req);
    PVDX_ASSERT(metadata.closure_req == 1 && "closure_req");

    test_log("checksum_type: %d\n", metadata.checksum_type);
    PVDX_ASSERT(metadata.checksum_type == 0 && "checksum_type");

    test_log("file_length: %u\n", metadata.file_length);
    PVDX_ASSERT(metadata.file_length == 256 && "file_length");

    test_log("source_id: 0x%02x\n", metadata.source_id);
    PVDX_ASSERT(metadata.source_id == 0x0A && "source_id");

    test_log("dest_id: 0x%02x\n", metadata.dest_id);
    PVDX_ASSERT(metadata.dest_id == 0x0B && "dest_id");

    test_log("options.len: %d\n", metadata.options.len);
    PVDX_ASSERT(metadata.options.len == 0 && "metadata options empty");

    test_log("cfdp eof parse test:\n");
    uint8_t raw_eof[] = {0x00, 0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x00, 0x01, 0x00};
    cfdp_pdu_eof_t eof;
    ret = cfdp_pdu_eof_parse(raw_eof, sizeof(raw_eof), false, &eof);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 9 && "eof parse return");

    test_log("condition_code: %d\n", eof.condition_code);
    PVDX_ASSERT(eof.condition_code == CFDP_COND_NOERROR && "condition_code");

    test_log("checksum: 0x%08x\n", eof.checksum);
    PVDX_ASSERT(eof.checksum == 0xDEADBEEF && "checksum");

    test_log("filesize: %u\n", eof.filesize);
    PVDX_ASSERT(eof.filesize == 256 && "filesize");

    test_log("fault_entity_id.len: %d\n", eof.fault_entity_id.len);
    PVDX_ASSERT(eof.fault_entity_id.len == 0 && "fault_entity_id empty");

    test_log("cfdp filedata parse test:\n");
    uint8_t raw_filedata[] = {0x00, 0x00, 0x04, 0x00, 0xCA, 0xFE, 0xBA, 0xBE};
    cfdp_pdu_filedata_t filedata;
    ret = cfdp_pdu_filedata_parse(raw_filedata, sizeof(raw_filedata), false, false, &filedata);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 8 && "filedata parse return");

    test_log("offset: %u\n", filedata.offset);
    PVDX_ASSERT(filedata.offset == 1024 && "offset");

    test_log("data.len: %d\n", filedata.data.len);
    PVDX_ASSERT(filedata.data.len == 4 && "data length");

    test_log("data[0]: 0x%02x\n", filedata.data.data[0]);
    PVDX_ASSERT(filedata.data.data[0] == 0xCA && "data[0]");

    test_log("data[1]: 0x%02x\n", filedata.data.data[1]);
    PVDX_ASSERT(filedata.data.data[1] == 0xFE && "data[1]");

    // finished no error
    test_log("cfdp fin no error parse test:\n");
    uint8_t raw_fin[] = {0x03, 0x01, 0x00};
    cfdp_pdu_finished_t fin;
    ret = cfdp_pdu_finished_parse(raw_fin, sizeof(raw_fin), &fin);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 3 && "finished parse return");

    test_log("cfdp fin condition code: %u\n", fin.condition_code);
    PVDX_ASSERT(fin.condition_code == CFDP_COND_NOERROR && "finished condition code");

    test_log("cfdp fin delivery code: %u\n", fin.delivery_code);
    PVDX_ASSERT(fin.delivery_code == 0 && "finished delivery code");

    test_log("cfdp fin file status: %u\n", fin.file_status);
    PVDX_ASSERT(fin.file_status == 0b11 && "finished file status"); // status unreported

    test_log("cfdp fin filestore response len: %u\n", fin.filestore_responses.len);
    PVDX_ASSERT(fin.filestore_responses.len == 0 && "finished filestore resp len");

    // finished with no filestore response TLV, which is optional
    test_log("cfdp fin without filestore tlv parse test:\n");
    uint8_t raw_fin_bare[] = {0x03};
    ret = cfdp_pdu_finished_parse(raw_fin_bare, sizeof(raw_fin_bare), &fin);
    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 1 && "bare finished parse return");
    PVDX_ASSERT(fin.condition_code == CFDP_COND_NOERROR && fin.filestore_responses.len == 0 && "bare finished fields");

    // finished error
    test_log("cfdp fin error parse test:\n");

    uint8_t raw_fin_err[] = {0x37, 0x01, 0x00, 0x06, 0x01, 0x44};
    ret = cfdp_pdu_finished_parse(raw_fin_err, sizeof(raw_fin_err), &fin);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT(ret == 6 && "finished parse return");

    test_log("cfdp fin condition code: %u\n", fin.condition_code);
    PVDX_ASSERT(fin.condition_code == CFDP_COND_INVALID_TRANSMISSION && "finished condition code");

    test_log("cfdp fin delivery code: %u\n", fin.delivery_code);
    PVDX_ASSERT(fin.delivery_code == 1 && "finished delivery code");

    test_log("cfdp fin file status: %u\n", fin.file_status);
    PVDX_ASSERT(fin.file_status == 0b11 && "finished file status"); // status unreported

    test_log("cfdp fin filestore response len: %u\n", fin.filestore_responses.len);
    PVDX_ASSERT(fin.filestore_responses.len == 0 && "finished filestore resp len");

    test_log("cfdp fin fault location length: %u\n", fin.fault_entity_id.len);
    PVDX_ASSERT(fin.fault_entity_id.len == 1 && "finished fault location len");

    test_log("cfdp fin fault location data: %u\n", fin.fault_entity_id.data);
    PVDX_ASSERT(*fin.fault_entity_id.data == 0x44 && "finished fault location data");

    // ack PDU
    test_log("cfdp ack parse test:\n");

    uint8_t raw_ack[] = {0x51, 0x0D};
    cfdp_pdu_ack_t ack;
    ret = cfdp_pdu_ack_parse(raw_ack, sizeof(raw_ack), &ack);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT_MSG(ret == 2, "ack condition code");

    test_log("cfdp ack dir code of acked pdu: %u\n", ack.directive_code);
    PVDX_ASSERT_MSG(ack.directive_code == CFDP_DIR_FINISHED, "ack directive code");

    test_log("cfdp ack directive subtype code: %u\n", ack.directive_subtype_code);
    PVDX_ASSERT_MSG(ack.directive_subtype_code == 0b0001, "ack directive subtype code");

    test_log("cfdp ack condition code: %u\n", ack.condition_code);
    PVDX_ASSERT_MSG(ack.condition_code == CFDP_COND_NOERROR, "ack condition code");

    test_log("cfdp ack transaction status: %u\n", ack.transaction_status);
    PVDX_ASSERT_MSG(ack.transaction_status == 0b01, "ack transaction status");

    // nak PDU
    test_log("cfdp nak parse test:\n");

    uint8_t raw_nak[] = {0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04};
    cfdp_pdu_nak_t nak;
    ret = cfdp_pdu_nak_parse(raw_nak, sizeof(raw_nak), &nak);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT_MSG(ret == 8, "nak parse return");

    test_log("cfdp nak start offset: %u\n", nak.start_of_scope);
    PVDX_ASSERT_MSG(nak.start_of_scope == 0x00000001, "nak start offset");

    test_log("cfdp nak end offset: %u\n", nak.end_of_scope);
    PVDX_ASSERT_MSG(nak.end_of_scope == 0x01020304, "nak end offset");

    // segment request PDU
    test_log("cfdp segment request parse test:\n");

    uint8_t raw_seg_req[] = {0x00, 0x00, 0x00, 0x01, 0x01, 0x02, 0x03, 0x04};
    cfdp_pdu_segment_request_t seg_req;
    ret = cfdp_pdu_segment_request_parse(raw_seg_req, sizeof(raw_seg_req), &seg_req);

    test_log("return value: %d\n", ret);
    PVDX_ASSERT_MSG(ret == 8, "segment request parse return");

    test_log("cfdp segment request start offset: %u\n", seg_req.start_offset);
    PVDX_ASSERT_MSG(seg_req.start_offset == 0x00000001, "segment request start offset");

    test_log("cfdp segment request end offset: %u\n", seg_req.end_offset);
    PVDX_ASSERT_MSG(seg_req.end_offset == 0x01020304, "segment request end offset");

    // Prepare Header Test
    test_log("cfdp prepare header test:\n");

    cfdp_transaction_t txn = {.checksum_type = 15,
                              .condition_code = CFDP_COND_NOERROR,
                              .delivery_complete = false,
                              .dest_entity_id = 0x1111,
                              .transaction_id = {.entity_id = 0x2222, .seq_num = 0x1},
                              .direction = CFDP_SEND,
                              .file_offset = 0,
                              .reliable_mode = true,
                              .stream = RADIO_STREAM_IMAGE,
                              .state = CFDP_SEND_STATE_METADATA_SEND};

    uint8_t buff[16];

    ret = cfdp_prepare_pdu_header(buff, &txn, 266, CFDP_FILE_DIRECTIVE);
    test_log("return value: %d\n", ret);
    PVDX_ASSERT_MSG(ret == 16, "prepare header return");

    cfdp_pdu_header_parse(buff, sizeof(buff), &header);

    test_log("version_number: %d\n", header.version_number);
    PVDX_ASSERT(header.version_number == CFDP_VERSION_NUMBER && "version_number");

    test_log("pdu_type: %d\n", header.pdu_type);
    PVDX_ASSERT(header.pdu_type == CFDP_PDU_TYPE_DIRECTIVE && "pdu_type");

    test_log("pdu_data_length: %d\n", header.pdu_data_length);
    PVDX_ASSERT(header.pdu_data_length == 266 && "pdu_data_length");

    test_log("entity_id_len: %d\n", header.entity_id_len);
    PVDX_ASSERT(header.entity_id_len == 4 && "entity_id_len");

    test_log("dest_entity_id: %d\n", header.dest_entity_id);
    PVDX_ASSERT(header.dest_entity_id == 0x1111 && "dest_entity_id");

    test_log("source_entity_id: %d\n", header.source_entity_id);
    PVDX_ASSERT(header.source_entity_id == 0x2222 && "source_entity_id");

    test_log("transaction_seq: %d\n", header.transaction_seq);
    PVDX_ASSERT(header.transaction_seq == 0x1 && "transaction_seq");

    // ------- CFDP SEND TESTS ---------

    // Send Metadata Test
    txn = (cfdp_transaction_t){0};

    txn.file_size = 0xDEADBEEF;
    txn.state = CFDP_SEND_STATE_METADATA_SEND;
    txn.reliable_mode = true;
    txn.checksum_type = 0;

    ret = cfdp_send_metadata(&txn);

    test_log("metadata return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "metadata_return");

    uint8_t *md_raw = &test_mem[17];

    test_log("metadata byte 1: %x\n", md_raw[0]);
    PVDX_ASSERT(md_raw[0] == 0x00 && "closure + checksum type");

    test_log("metadata filesize: b1: %x b2: %x b3: %x b4: %x (Big Endian)\n", md_raw[1], md_raw[2], md_raw[3], md_raw[4]);
    PVDX_ASSERT(md_raw[1] == 0xDE && md_raw[2] == 0xAD && md_raw[3] == 0xBE && md_raw[4] == 0xEF && "file size");

    // Send Filedata/EOF Test
    txn = (cfdp_transaction_t){0};
    txn.file_size = 0x01;
    txn.condition_code = 0; // No ERROR
    uint8_t data = 0xCC;
    txn.file_data = &data;
    txn.checksum_type = 15;
    txn.source_filename = (cfdp_lv_t){.length = 0, .value = NULL};
    txn.dest_filename = (cfdp_lv_t){.length = 0, .value = NULL};

    // Filedata
    ret = cfdp_send_filedata(&txn, 0, 1);

    test_log("filedata return: %d\n", ret);
    PVDX_ASSERT(ret == 1 && "filedata return");

    uint8_t *fd_raw = &test_mem[16];

    test_log("fd offset: b1: %x b2: %x b3: %x b4: %x (Big Endian)\n", fd_raw[0], fd_raw[1], fd_raw[2], fd_raw[3]);
    PVDX_ASSERT(fd_raw[0] == 0x00 && fd_raw[1] == 0x00 && fd_raw[2] == 0x00 && fd_raw[3] == 0x00 && "offset");

    test_log("fd data: %x\n", fd_raw[4]);
    PVDX_ASSERT(fd_raw[4] == 0xCC && "file_data");

    txn.file_offset = 1;

    // EOF
    ret = cfdp_send_eof(&txn);

    test_log("eof return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "eof_return");

    uint8_t *eof_raw = &test_mem[17];

    test_log("eof byte 1: %x\n", md_raw[0]);
    PVDX_ASSERT(eof_raw[0] == 0 && "condition code");

    test_log("eof checksum: b1: %x b2: %x b3: %x b4: %x (Big Endian)\n", eof_raw[1], eof_raw[2], eof_raw[3], eof_raw[4]);
    PVDX_ASSERT(eof_raw[1] == 0xCC && eof_raw[2] == 0x00 && eof_raw[3] == 0x00 && eof_raw[4] == 0x00 && "checksum");

    test_log("eof file size: b1: %x b2: %x b3: %x b4: %x (Big Endian)\n", eof_raw[5], eof_raw[6], eof_raw[7], eof_raw[8]);
    PVDX_ASSERT(eof_raw[5] == 0x00 && eof_raw[6] == 0x00 && eof_raw[7] == 0x00 && eof_raw[8] == 0x01 && "file_size");

    // Send FIN Test (delivery complete, no error)
    txn = (cfdp_transaction_t){0};

    txn.reliable_mode = true;
    txn.condition_code = CFDP_COND_NOERROR;
    txn.delivery_complete = true;

    ret = cfdp_send_fin(&txn);

    test_log("fin return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "fin_return");

    test_log("fin directive code: %x\n", test_mem[16]);
    PVDX_ASSERT(test_mem[16] == 0x05 && "fin directive code");

    uint8_t *fin_raw = &test_mem[17];

    test_log("fin flags byte: %x\n", fin_raw[0]);
    // condition code (4b) | spare (1b) | delivery code (1b) | file status (2b, hardcoded to 0)
    PVDX_ASSERT(fin_raw[0] == 0x00 && "no error + data complete + file status 0");

    test_log("fin filestore response TLV: type: %x length: %x\n", fin_raw[1], fin_raw[2]);
    PVDX_ASSERT(fin_raw[1] == CFDP_TLV_FILESTORE_RESPONSE && fin_raw[2] == 0x00 && "empty filestore response TLV");

    // Send FIN with error / incomplete delivery
    txn.condition_code = 5; // File checksum failure
    txn.delivery_complete = false;

    ret = cfdp_send_fin(&txn);

    test_log("fin (error) return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "fin_error_return");

    test_log("fin (error) directive code: %x\n", test_mem[16]);
    PVDX_ASSERT(test_mem[16] == 0x05 && "fin (error) directive code");

    test_log("fin (error) flags byte: %x\n", fin_raw[0]);
    PVDX_ASSERT(fin_raw[0] == 0x54 && "checksum failure + data incomplete + file status 0");

    test_log("fin (error) filestore response TLV: type: %x length: %x\n", fin_raw[1], fin_raw[2]);
    PVDX_ASSERT(fin_raw[1] == CFDP_TLV_FILESTORE_RESPONSE && fin_raw[2] == 0x00 && "empty filestore response TLV");

    test_log("fin (error) fault location TLV: type: %x length: %x\n", fin_raw[3], fin_raw[4]);
    PVDX_ASSERT(fin_raw[3] == CFDP_TLV_ENTITY_ID && fin_raw[4] == 0x04 && "entity id TLV header");

    test_log("fin (error) fault entity id: b1: %x b2: %x b3: %x b4: %x (Big Endian)\n", fin_raw[5], fin_raw[6], fin_raw[7], fin_raw[8]);
    PVDX_ASSERT(fin_raw[5] == ((ENTITY_ID_SPACECRAFT >> 24) & 0xFF) && fin_raw[6] == ((ENTITY_ID_SPACECRAFT >> 16) & 0xFF) &&
                fin_raw[7] == ((ENTITY_ID_SPACECRAFT >> 8) & 0xFF) && fin_raw[8] == (ENTITY_ID_SPACECRAFT & 0xFF) &&
                "fault location entity id");

    // Send ACK (of EOF) Test
    txn = (cfdp_transaction_t){0};

    txn.reliable_mode = true;
    txn.direction = CFDP_RECV; // receiver acknowledging the sender's EOF

    ret = cfdp_send_ack(&txn, 0x04 /* EOF */, 0 /* subtype */, 0 /* No error */, 2 /* terminated */);

    test_log("ack return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "ack_return");

    test_log("ack directive code: %x\n", test_mem[16]);
    PVDX_ASSERT(test_mem[16] == 0x06 && "ack directive code");

    uint8_t *ack_raw = &test_mem[17];

    test_log("ack byte 1: %x\n", ack_raw[0]);
    PVDX_ASSERT(ack_raw[0] == 0x40 && "acked directive code (EOF) + subtype");

    test_log("ack byte 2: %x\n", ack_raw[1]);
    PVDX_ASSERT(ack_raw[1] == 0x02 && "condition code + transaction status (terminated)");

    // Send ACK (of FIN) Test
    txn.direction = CFDP_SEND; // sender acknowledging the receiver's FIN

    ret = cfdp_send_ack(&txn, 0x05 /* FIN */, 1 /* subtype */, 0 /* No error */, 3 /* unrecognized */);

    test_log("ack (fin) return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "ack_fin_return");

    test_log("ack (fin) directive code: %x\n", test_mem[16]);
    PVDX_ASSERT(test_mem[16] == 0x06 && "ack (fin) directive code");

    test_log("ack (fin) byte 1: %x byte 2: %x\n", ack_raw[0], ack_raw[1]);
    PVDX_ASSERT(ack_raw[0] == 0x51 && ack_raw[1] == 0x03 && "FIN ack: directive/subtype + transaction status");

    // Send Stale ACK Test (acknowledges a FIN for a transaction that has already been cleared)
    cfdp_pdu_header_t stale_header = {0};
    stale_header.version_number = 1;
    stale_header.pdu_type = 0; // File directive
    stale_header.direction = 1;
    stale_header.transmission_mode = 0; // Acknowledged
    stale_header.crc = 0;
    stale_header.largefile = 0;
    stale_header.entity_id_len = 3; // 4 byte IDs
    stale_header.source_entity_id = 0x0A0B0C0D;
    stale_header.transaction_seq = 0x01020304;
    stale_header.dest_entity_id = 0x00000042;

    ret = cfdp_send_stale_ack(&stale_header, 0x00);

    test_log("stale ack return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "stale_ack_return");

    test_log("stale ack directive code: %x\n", test_mem[16]);
    PVDX_ASSERT(test_mem[16] == 0x06 && "stale ack directive code");

    test_log("stale ack byte 1: %x byte 2: %x\n", ack_raw[0], ack_raw[1]);
    PVDX_ASSERT(ack_raw[0] == 0x51 && ack_raw[1] == 0x02 && "acked directive (FIN) + subtype + no error + terminated");

    // Stale ACK with a condition code
    ret = cfdp_send_stale_ack(&stale_header, 0x05);

    test_log("stale ack (cc) return: %d\n", ret);
    PVDX_ASSERT(ret == 0 && "stale_ack_cc_return");

    test_log("stale ack (cc) byte 1: %x byte 2: %x\n", ack_raw[0], ack_raw[1]);
    PVDX_ASSERT(ack_raw[0] == 0x51 && ack_raw[1] == 0x52 && "FIN ack + condition code 5 + terminated");

    // Stale ACK with NULL header
    ret = cfdp_send_stale_ack(NULL, 0x00);

    test_log("stale ack (null) return: %d\n", ret);
    PVDX_ASSERT(ret == -1 && "stale_ack_null_return");

    // Send Metadata NAK Test
    cfdp_pdu_header_t md_nak_header = stale_header; // same values, direction is set by the function

    ret = cfdp_send_metadata_nak(&md_nak_header);

    test_log("metadata nak return: %d\n", ret);
    PVDX_ASSERT(ret == 33 && "metadata_nak_return (bytes sent)");

    test_log("metadata nak directive code: %x\n", test_mem[16]);
    PVDX_ASSERT(test_mem[16] == 0x08 && "metadata nak directive code");

    uint8_t *mnak_raw = &test_mem[17];

    test_log("metadata nak body (all 15 bytes should be zero)\n");
    for (int i = 0; i < 16; i++) {
        PVDX_ASSERT(mnak_raw[i] == 0x00 && "metadata nak body zeroed");
    }

    // Metadata NAK with NULL header
    ret = cfdp_send_metadata_nak(NULL);

    test_log("metadata nak (null) return: %d\n", ret);
    PVDX_ASSERT(ret == -1 && "metadata_nak_null_return");
}

void test_uslp(void) {
    test_log("----- testing uslp -----\n");

    // All frames below have a valid FECF, so each rejection test fails for the reason it names
    // rather than on the CRC. The 4-octet FECFs were generated with the IEEE 802.3 CRC-32 (Python's
    // zlib.crc32), stored most significant octet first, independently of uslp.c. Every frame the parser
    // should accept carries our own SCID (CCSDS_SCID), since frames for other spacecraft are rejected

    // SCID 0x0001, destination, VCID 5, MAP 3, expedited, 1-octet VC count of 0, rule 111, UPID 0, carrying an
    // 8-byte space packet. These are exactly the bytes uslp_mapp_request builds for that packet
    uint8_t basic[] = {0xC0, 0x00, 0x18, 0xA6, 0x00, 0x14, 0x81, 0x00, 0xE0, 0x08, 0x01,
                       0xC0, 0x00, 0x00, 0x01, 0xAA, 0xBB, 0xFD, 0xBF, 0x37, 0x37};
    uint8_t basic_payload[] = {0x08, 0x01, 0xC0, 0x00, 0x00, 0x01, 0xAA, 0xBB};
    uslp_transfer_frame_view_t view;
    bool err;

    test_log("uslp parse basic frame test:\n");
    err = uslp_transfer_frame_parse(&view, basic, sizeof(basic));
    PVDX_ASSERT_MSG(!err, "basic frame parse\n");
    PVDX_ASSERT_MSG(view.primary_header.version_num == USLP_TFVN, "basic version_num\n");
    PVDX_ASSERT_MSG(view.primary_header.spacecraft_id == CCSDS_SCID, "basic spacecraft_id\n");
    PVDX_ASSERT_MSG(view.primary_header.src_or_dest == USLP_SCID_IS_DESTINATION, "basic src_or_dest\n");
    PVDX_ASSERT_MSG(view.primary_header.virtual_channel_id == 5, "basic virtual_channel_id\n");
    PVDX_ASSERT_MSG(view.primary_header.map_id == 3, "basic map_id\n");
    PVDX_ASSERT_MSG(view.primary_header.end_of_frame_primary_header_flag == 0, "basic end_of_frame_primary_header_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.frame_length == sizeof(basic) - 1, "basic frame_length\n");
    PVDX_ASSERT_MSG(view.primary_header.bypass_sequence_control_flag == USLP_QOS_EXPEDITED, "basic bypass_sequence_control_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.protocol_control_command_flag == 0, "basic protocol_control_command_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.ocf_flag == 0, "basic ocf_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count_length == 1, "basic vc_frame_count_length\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count == 0, "basic vc_frame_count\n");
    PVDX_ASSERT_MSG(view.data_field_header.tfdz_construction_rules == USLP_TFDZ_NO_SEGMENT, "basic tfdz_construction_rules\n");
    PVDX_ASSERT_MSG(view.data_field_header.protocol_identifier == USLP_UPID_SPACE_PACKETS, "basic protocol_identifier\n");
    PVDX_ASSERT_MSG(view.datafield == &basic[9], "basic datafield points into the input\n");
    PVDX_ASSERT_MSG(view.datafield_len == sizeof(basic_payload), "basic datafield_len\n");
    PVDX_ASSERT_MSG(memcmp(view.datafield, basic_payload, sizeof(basic_payload)) == 0, "basic datafield contents\n");

    // SCID 0x0001, destination, VCID 62, MAP 15, sequence controlled, protocol control command,
    // 7-octet VC count of 0x00123456789ABCDE, rule 011, UPID 5, a 3-byte payload, and an OCF of 0xDEADBEEF
    test_log("uslp parse max-field frame test:\n");
    uint8_t max[] = {0xC0, 0x00, 0x1F, 0xDE, 0x00, 0x19, 0x4F, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC,
                     0xDE, 0x65, 0x11, 0x22, 0x33, 0xDE, 0xAD, 0xBE, 0xEF, 0x39, 0x19, 0x1C, 0xFB};
    uint8_t max_payload[] = {0x11, 0x22, 0x33};
    err = uslp_transfer_frame_parse(&view, max, sizeof(max));
    PVDX_ASSERT_MSG(!err, "max frame parse\n");
    PVDX_ASSERT_MSG(view.primary_header.spacecraft_id == CCSDS_SCID, "max spacecraft_id\n");
    PVDX_ASSERT_MSG(view.primary_header.src_or_dest == USLP_SCID_IS_DESTINATION, "max src_or_dest\n");
    PVDX_ASSERT_MSG(view.primary_header.virtual_channel_id == 62, "max virtual_channel_id\n");
    PVDX_ASSERT_MSG(view.primary_header.map_id == 15, "max map_id\n");
    PVDX_ASSERT_MSG(view.primary_header.bypass_sequence_control_flag == USLP_QOS_SEQUENCE_CONTROLLED, "max bypass_sequence_control_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.protocol_control_command_flag == 1, "max protocol_control_command_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.ocf_flag == 1, "max ocf_flag\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count_length == 7, "max vc_frame_count_length\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count == 0x00123456789ABCDEull, "max vc_frame_count\n");
    PVDX_ASSERT_MSG(view.data_field_header.tfdz_construction_rules == USLP_TFDZ_BYTE_STREAM, "max tfdz_construction_rules\n");
    PVDX_ASSERT_MSG(view.data_field_header.protocol_identifier == 5, "max protocol_identifier\n");
    // The OCF sits between the data zone and the FECF, and must not be counted as data
    PVDX_ASSERT_MSG(view.datafield_len == sizeof(max_payload), "max datafield_len excludes OCF\n");
    PVDX_ASSERT_MSG(memcmp(view.datafield, max_payload, sizeof(max_payload)) == 0, "max datafield contents\n");

    // SCID 0x0001, source, VCID 1, no VC count at all, and an empty data zone
    test_log("uslp parse empty frame test:\n");
    uint8_t empty[] = {0xC0, 0x00, 0x10, 0x20, 0x00, 0x0B, 0x80, 0xE0, 0x4A, 0x4F, 0x20, 0x13};
    err = uslp_transfer_frame_parse(&view, empty, sizeof(empty));
    PVDX_ASSERT_MSG(!err, "empty frame parse\n");
    PVDX_ASSERT_MSG(view.primary_header.spacecraft_id == CCSDS_SCID, "empty spacecraft_id\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count_length == 0, "empty vc_frame_count_length\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count == 0, "empty vc_frame_count\n");
    PVDX_ASSERT_MSG(view.datafield_len == 0, "empty datafield_len\n");

    test_log("uslp parse length tests:\n");
    // Bytes after the end given by the frame length field are ignored
    uint8_t padded[sizeof(basic) + 4] = {0};
    memcpy(padded, basic, sizeof(basic));
    err = uslp_transfer_frame_parse(&view, padded, sizeof(padded));
    PVDX_ASSERT_MSG(!err, "trailing bytes accepted\n");
    PVDX_ASSERT_MSG(view.datafield_len == sizeof(basic_payload), "trailing bytes not counted as data\n");

    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, basic, sizeof(basic) - 1), "input shorter than frame length rejected\n");
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, basic, USLP_PRIMARY_HEADER_FIXED_SIZE - 1), "input shorter than header rejected\n");
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, basic, 0), "empty input rejected\n");

    // Header claims a 7-octet VC count and an OCF, but the frame length only covers 11 octets
    uint8_t too_short[] = {0xC0, 0x00, 0x10, 0x00, 0x00, 0x0A, 0x0F, 0x5B, 0xC1, 0x22, 0x6C};
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, too_short, sizeof(too_short)), "frame too short for its headers rejected\n");

    test_log("uslp parse FECF tests:\n");
    uint8_t corrupted[sizeof(basic)];

    memcpy(corrupted, basic, sizeof(basic));
    corrupted[12] ^= 0x01; // one bit of the data zone
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, corrupted, sizeof(corrupted)), "corrupted data zone rejected\n");

    memcpy(corrupted, basic, sizeof(basic));
    corrupted[3] ^= 0x02; // one bit of the MAP ID (a spacecraft ID bit would be caught by the SCID check instead)
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, corrupted, sizeof(corrupted)), "corrupted header rejected\n");

    memcpy(corrupted, basic, sizeof(basic));
    corrupted[sizeof(corrupted) - 1] ^= 0x80; // one bit of the FECF itself
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, corrupted, sizeof(corrupted)), "corrupted FECF rejected\n");

    test_log("uslp parse unsupported frame tests:\n");
    memcpy(corrupted, basic, sizeof(basic));
    corrupted[0] &= 0x0F; // TFVN 0000 (a TM frame), which is checked before the FECF
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, corrupted, sizeof(corrupted)), "wrong TFVN rejected\n");

    // Same as basic, but addressed to another spacecraft (SCID 0xABCD), with a valid FECF
    uint8_t other_scid[] = {0xCA, 0xBC, 0xD8, 0xA6, 0x00, 0x14, 0x81, 0x00, 0xE0, 0x08, 0x01,
                            0xC0, 0x00, 0x00, 0x01, 0xAA, 0xBB, 0x41, 0x28, 0x18, 0x77};
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, other_scid, sizeof(other_scid)), "frame for another spacecraft rejected\n");

    // Same as basic, but with the End of Frame Primary Header flag set (a truncated frame)
    uint8_t truncated[] = {0xC0, 0x00, 0x18, 0xA7, 0x00, 0x14, 0x81, 0x00, 0xE0, 0x08, 0x01,
                           0xC0, 0x00, 0x00, 0x01, 0xAA, 0xBB, 0x60, 0xB0, 0xD6, 0x41};
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, truncated, sizeof(truncated)), "truncated frame rejected\n");

    // Same as basic, but with TFDZ construction rule 000, which needs a First Header Pointer
    uint8_t rule_000[] = {0xC0, 0x00, 0x18, 0xA6, 0x00, 0x14, 0x81, 0x00, 0x00, 0x08, 0x01,
                          0xC0, 0x00, 0x00, 0x01, 0xAA, 0xBB, 0xC7, 0x89, 0xB6, 0xDC};
    PVDX_ASSERT_MSG(uslp_transfer_frame_parse(&view, rule_000, sizeof(rule_000)), "TFDZ rule 000 rejected\n");

    // VC frame counts are module state that persists between calls, so these tests assume nothing
    // has sent on VCs 5-7 since boot. That holds because tests run before any task is started
    test_log("uslp mapp request rejection tests:\n");
    uint32_t gmap_id = ((uint32_t)USLP_TFVN << 26) | ((uint32_t)CCSDS_SCID << 10) | (5u << 4) | 3u;
    uint32_t gmap_id_bad_tfvn = ((uint32_t)CCSDS_SCID << 10) | (5u << 4) | 3u;
    uint32_t gmap_id_idle_vc = ((uint32_t)USLP_TFVN << 26) | ((uint32_t)CCSDS_SCID << 10) | ((uint32_t)USLP_IDLE_ONLY_FRAME_INDEX << 4);
    uint32_t gmap_id_vc6 = ((uint32_t)USLP_TFVN << 26) | ((uint32_t)CCSDS_SCID << 10) | (6u << 4);
    uint32_t gmap_id_vc7 = ((uint32_t)USLP_TFVN << 26) | ((uint32_t)CCSDS_SCID << 10) | (7u << 4);
    // Static so a full-size frame doesn't use up the test's stack
    static uint8_t sent[USLP_MAX_FRAME_SIZE];
    size_t sent_len;

    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id_bad_tfvn, SPP_VERSION_NUMBER, 0,
                            USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(err, "mapp request with wrong TFVN rejected\n");
    PVDX_ASSERT_MSG(sent_len == 0, "mapp request with wrong TFVN writes nothing\n");

    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id_idle_vc, SPP_VERSION_NUMBER, 0,
                            USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(err, "mapp request on idle-only VC 63 rejected\n");
    PVDX_ASSERT_MSG(sent_len == 0, "mapp request on idle-only VC 63 writes nothing\n");

    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, 7, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(err, "mapp request with non-SPP PVN rejected\n");
    PVDX_ASSERT_MSG(sent_len == 0, "mapp request with non-SPP PVN writes nothing\n");

    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, SPP_VERSION_NUMBER, 0,
                            USLP_QOS_SEQUENCE_CONTROLLED);
    PVDX_ASSERT_MSG(err, "mapp request with sequence controlled QoS rejected\n");
    PVDX_ASSERT_MSG(sent_len == 0, "mapp request with sequence controlled QoS writes nothing\n");

    // One byte short of what the basic frame needs
    sent_len = sizeof(basic) - 1;
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(err, "mapp request into too small a buffer rejected\n");
    PVDX_ASSERT_MSG(sent_len == 0, "mapp request into too small a buffer writes nothing\n");

    PVDX_ASSERT_MSG(
        uslp_mapp_request(NULL, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED),
        "mapp request with NULL buffer rejected\n");

    test_log("uslp mapp request send tests:\n");
    // A buffer exactly the size of the frame is enough
    sent_len = sizeof(basic);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(!err, "mapp request sent\n");
    // The first frame on VC 5 has a count of 0 (rejected requests above must not have used one up),
    // so it must match the independently built vector exactly
    PVDX_ASSERT_MSG(sent_len == sizeof(basic), "first frame length\n");
    PVDX_ASSERT_MSG(memcmp(sent, basic, sizeof(basic)) == 0, "first frame matches reference bytes\n");

    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(!err, "second mapp request sent\n");
    PVDX_ASSERT_MSG(sent_len == sizeof(basic), "second frame length\n");
    err = uslp_transfer_frame_parse(&view, sent, sent_len);
    PVDX_ASSERT_MSG(!err, "second frame parses\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count == 1, "second frame count\n");
    PVDX_ASSERT_MSG(view.datafield_len == sizeof(basic_payload), "second frame datafield_len\n");
    PVDX_ASSERT_MSG(memcmp(view.datafield, basic_payload, sizeof(basic_payload)) == 0, "second frame datafield contents\n");

    test_log("uslp mapp request frame size tests:\n");
    // Largest packet that still fits in one frame with a 1-octet VC count
    static uint8_t big_payload[USLP_MAX_FRAME_SIZE];
    uint16_t max_payload_len = USLP_MAX_FRAME_SIZE - USLP_PRIMARY_HEADER_FIXED_SIZE - 1 - USLP_DATA_FIELD_HEADER_SIZE - USLP_FECF_SIZE;
    for (uint16_t i = 0; i < sizeof(big_payload); i++) {
        big_payload[i] = (uint8_t)(i * 7);
    }

    // Too big for USLP_MAX_FRAME_SIZE, even though the buffer itself is bigger than that
    static uint8_t big_buf[USLP_MAX_FRAME_SIZE + 16];
    sent_len = sizeof(big_buf);
    err = uslp_mapp_request(big_buf, &sent_len, big_payload, max_payload_len + 1, gmap_id, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(err, "oversized mapp request rejected\n");
    PVDX_ASSERT_MSG(sent_len == 0, "oversized mapp request writes nothing\n");

    // A rejected frame must not use up a count, so the next frame on VC 5 is 2, not 3
    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(!err, "mapp request after oversized request sent\n");
    err = uslp_transfer_frame_parse(&view, sent, sent_len);
    PVDX_ASSERT_MSG(!err, "frame after oversized request parses\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count == 2, "no count gap after oversized request\n");

    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, big_payload, max_payload_len, gmap_id_vc7, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(!err, "max size mapp request sent\n");
    PVDX_ASSERT_MSG(sent_len == USLP_MAX_FRAME_SIZE, "max size frame fills USLP_MAX_FRAME_SIZE\n");
    err = uslp_transfer_frame_parse(&view, sent, sent_len);
    PVDX_ASSERT_MSG(!err, "max size frame parses\n");
    PVDX_ASSERT_MSG(view.primary_header.virtual_channel_id == 7, "max size frame virtual_channel_id\n");
    PVDX_ASSERT_MSG(view.datafield_len == max_payload_len, "max size frame datafield_len\n");
    PVDX_ASSERT_MSG(memcmp(view.datafield, big_payload, max_payload_len) == 0, "max size frame datafield contents\n");

    test_log("uslp mapp request per-VC count tests:\n");
    // Each VC keeps its own count, so VC 6 starts at 0 even though VC 5 has sent 3 frames
    sent_len = sizeof(sent);
    err = uslp_mapp_request(sent, &sent_len, basic_payload, sizeof(basic_payload), gmap_id_vc6, SPP_VERSION_NUMBER, 0, USLP_QOS_EXPEDITED);
    PVDX_ASSERT_MSG(!err, "mapp request on VC 6 sent\n");
    err = uslp_transfer_frame_parse(&view, sent, sent_len);
    PVDX_ASSERT_MSG(!err, "VC 6 frame parses\n");
    PVDX_ASSERT_MSG(view.primary_header.virtual_channel_id == 6, "VC 6 frame virtual_channel_id\n");
    PVDX_ASSERT_MSG(view.primary_header.vc_frame_count == 0, "VC 6 has its own count\n");
}

// Floats are compared bit for bit, since parsing must give back exactly the value that was sent
static bool same_float(float a, float b) {
    return memcmp(&a, &b, sizeof(a)) == 0;
}

void test_telemetry_downlink(void) {
    test_log("----- testing telemetry downlink -----\n");

    // Static so these don't use up the test's stack
    static tel_downlink_t downlink;
    // Larger than a downlink packet, so we can check nothing is written past one
    static uint8_t buf[TELEMETRY_DOWNLINK_SIZE + 8];
    bool err;

    memset(&downlink, 0, sizeof(downlink));
    downlink.boot = (tel_boot_data_t){
        .stage2_slot = 2,
        .repair = BOOT_REPAIR_DONE,
        .blocks_flagged = 0x4102030405060708ULL,
        .blocks_unfixed = 0x4002000400060008ULL,
    };
    downlink.magnetometer.revid_register = 0x5A;
    downlink.magnetometer.bist_register = 0xA5;
    downlink.magnetometer.raw_readings[0] = 1;
    downlink.magnetometer.raw_readings[1] = -2;
    downlink.magnetometer.raw_readings[2] = 0x12345678;
    downlink.magnetometer.gain_adjusted_readings[0] = 1.0f;
    downlink.magnetometer.gain_adjusted_readings[1] = -2.5f;
    downlink.magnetometer.gain_adjusted_readings[2] = 0.15625f;
    downlink.sensor_status.status[TEL_SENSOR_SBAND] = TEL_DEVICE_STATUS_BROKEN;
    downlink.sband.last_transmission_timestamp = 0xDEADBEEF;
    downlink.photodiode.raw_readings[17] = 0xABCD;
    downlink.state_machine.transition_times[7] = 0x55667788;
    downlink.adcs.opmode = TEL_ADCS_OPMODE_DETUMBLE_ONLY;
    downlink.adcs.flags = TEL_ADCS_FLAG_POINTING | TEL_ADCS_FLAG_IN_SUNLIGHT;
    downlink.adcs.filter_resets = 0x0102;
    downlink.adcs.tle_epoch_unix_time = 0xCAFEF00D;
    downlink.adcs.rej_gyro_stuck = 0x0102;
    downlink.adcs.rej_bad_dt = 0xFFFF;
    downlink.adcs.rej_pd_total = 0x1234;
    downlink.adcs.pd_failing_mask = (1u << 17) | (1u << 10) | 1u; // photodiodes 17, 10 and 0
    downlink.adcs.tle_accepted = 3;
    downlink.adcs.tle_rejected = 1;
    downlink.adcs.tle_last_reject = 2;
    downlink.adcs.orbit_fail_streak = 0xABCD;
    downlink.adcs.orbit_fail_reason = 4;
    downlink.adcs.gyro_fail_streak = 7;
    downlink.adcs.mag_bias_nT[0] = 1;
    downlink.adcs.mag_bias_nT[1] = -2;
    downlink.adcs.mag_bias_nT[2] = 0x1234;
    downlink.adcs.flags2 = TEL_ADCS_FLAG2_MAG_BIAS_APPLIED;
    downlink.adcs.coil_config = TEL_ADCS_COIL_ENABLED_Y | TEL_ADCS_COIL_REVERSED_X | TEL_ADCS_COIL_REVERSED_Y | TEL_ADCS_COIL_REVERSED_Z;
    downlink.adcs.mag_map[0] = 1;
    downlink.adcs.mag_map[1] = -2;
    downlink.adcs.mag_map[2] = 3;
    downlink.adcs.gyro_map[0] = -3;
    downlink.adcs.gyro_map[1] = 2;
    downlink.adcs.gyro_map[2] = -1;
    downlink.command_timestamps[15] = 0xCAFEBABE;
    downlink.mram.status = 0x39;
    downlink.os_errors.codes[0] = 0x8312002A;
    downlink.os_errors.times[ERROR_LOG_LENGTH - 1] = 0x11223344;
    downlink.os_errors.counts[ERROR_LOG_LENGTH - 1] = 0xABCD;
    downlink.os_errors.total = 0x55667788;
    downlink.thermistors.temps[0] = 1.0f;
    downlink.thermistors.temps[3] = -2.5f;
    downlink.sensor_status.status[TEL_SENSOR_THERMISTOR] = TEL_DEVICE_STATUS_BROKEN;
    downlink.sensor_status.status[TEL_SENSOR_GYRO] = TEL_DEVICE_STATUS_DISABLED;
    downlink.sensor_status.status[TEL_SENSOR_PHOTODIODES] = TEL_DEVICE_STATUS_BROKEN;
    downlink.sensor_status.status[TEL_SENSOR_BATTERY_1] = TEL_DEVICE_STATUS_BROKEN;
    downlink.sensor_status.status[TEL_SENSOR_BATTERY_4] = TEL_DEVICE_STATUS_DISABLED;

    // The expected bytes below were generated with Python's struct module, independently of telemetry.c.
    // Each assert costs RAM in the test image, so rather than comparing every byte, these check one section
    // near the start, one in the middle, and the last field, which together pin down every field's size and order
    const uint8_t expected_boot[] = {0x02, 0x04,
                                     0x41, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                     0x40, 0x02, 0x00, 0x04, 0x00, 0x06, 0x00, 0x08};
    // Sensor status, right after the 18-byte Boot section: gyro 1, photodiodes 2; S-band 2, battery 1 2; battery 4 1,
    // thermistors 2
    const uint8_t expected_status[] = {0x09, 0x28, 0x24};
    // Magnetometer, right after the sensor status
    uint8_t expected_mag[] = {0x5A, 0xA5,                                                              // revid, bist
                              0x00, 0x00, 0x00, 0x01, 0xFF, 0xFF, 0xFF, 0xFE, 0x12, 0x34, 0x56, 0x78,  // raw
                              0x3F, 0x80, 0x00, 0x00, 0xC0, 0x20, 0x00, 0x00, 0x3E, 0x20, 0x00, 0x00}; // gain adjusted
    // S-band last transmission timestamp
    uint8_t expected_sband[] = {0xDE, 0xAD, 0xBE, 0xEF};
    // ADCS opmode, flags, filter resets and TLE epoch, after its 15 floats
    uint8_t expected_adcs_tail[] = {0x01, 0x09, 0x01, 0x02, 0xCA, 0xFE, 0xF0, 0x0D};
    // ADCS rejects, right after the TLE epoch: 9 uint16 counters, the 3-byte photodiode mask, TLE accepted / rejected /
    // last reason, orbit fail streak and reason, gyro fail streak (29 bytes)
    uint8_t expected_adcs_rejects[] = {0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // gyro stuck .. mag nan
                                       0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x12, 0x34,             // gated, null, bad dt, pd total
                                       0x02, 0x04, 0x01,                                           // photodiode mask
                                       0x03, 0x01, 0x02,                                           // TLE accepted, rejected, reason
                                       0xAB, 0xCD, 0x04,                                           // orbit fail streak, reason
                                       0x00, 0x07};                                                // gyro fail streak
    // ADCS calibration and configuration, right after the rejects: hard-iron estimate (3 int16 nT), flags2, coil config,
    // magnetometer and gyro maps (3 int8 each), then the 2 reserved bytes (16 bytes, ending the ADCS section)
    uint8_t expected_adcs_config[] = {0x00, 0x01, 0xFF, 0xFE, 0x12, 0x34, // mag bias 1, -2, 0x1234 nT
                                      0x01, 0x3A,                         // flags2 (bias applied), coil config
                                      0x01, 0xFE, 0x03, 0xFD, 0x02, 0xFF, // mag map 1 -2 3, gyro map -3 2 -1
                                      0x00, 0x00};                        // reserved

    test_log("telemetry downlink serialize test:\n");
    memset(buf, 0xEE, sizeof(buf)); // nonzero, so we can tell nothing was written past the downlink
    err = telemetry_downlink_serialize(&downlink, buf, sizeof(buf));
    PVDX_ASSERT_MSG(!err, "downlink serialize\n");
    PVDX_ASSERT_MSG(TELEMETRY_DOWNLINK_SIZE == 506, "downlink is a 526-byte packet minus its 20 bytes of SPP headers\n");
    PVDX_ASSERT_MSG(memcmp(buf, expected_boot, sizeof(expected_boot)) == 0, "downlink boot bytes\n");
    PVDX_ASSERT_MSG(memcmp(&buf[18], expected_status, sizeof(expected_status)) == 0, "downlink sensor status bits\n");
    PVDX_ASSERT_MSG(memcmp(&buf[21], expected_mag, sizeof(expected_mag)) == 0, "downlink magnetometer bytes\n");
    PVDX_ASSERT_MSG(buf[93] == 0xAB && buf[94] == 0xCD, "downlink last photodiode (uint16)\n");
    PVDX_ASSERT_MSG(memcmp(&buf[121], expected_sband, sizeof(expected_sband)) == 0, "downlink sband bytes\n");
    PVDX_ASSERT_MSG(buf[225] == 0x55 && buf[226] == 0x66 && buf[227] == 0x77 && buf[228] == 0x88,
                    "downlink last transition time (uint32)\n");
    PVDX_ASSERT_MSG(memcmp(&buf[292], expected_adcs_tail, sizeof(expected_adcs_tail)) == 0, "downlink adcs tail bytes\n");
    PVDX_ASSERT_MSG(memcmp(&buf[300], expected_adcs_rejects, sizeof(expected_adcs_rejects)) == 0, "downlink adcs rejects bytes\n");
    PVDX_ASSERT_MSG(memcmp(&buf[329], expected_adcs_config, sizeof(expected_adcs_config)) == 0, "downlink adcs config bytes\n");
    // Literal offsets on purpose: these check the TEL_DOWNLINK_OFF_* table in telemetry.h rather than trusting it
    PVDX_ASSERT_MSG(TEL_DOWNLINK_OFF_ADCS == 232 && TEL_DOWNLINK_OFF_COMMANDS == 345 && TEL_DOWNLINK_OFF_MRAM == 409 &&
                        TEL_DOWNLINK_OFF_OS_ERRORS == 446 && TEL_DOWNLINK_OFF_THERMISTORS == 490 && TEL_DOWNLINK_USED_SIZE == 506,
                    "downlink layout table\n");
    PVDX_ASSERT_MSG(buf[405] == 0xCA && buf[406] == 0xFE && buf[407] == 0xBA && buf[408] == 0xBE,
                    "downlink last command timestamp (uint32)\n");
    PVDX_ASSERT_MSG(buf[409] == 0x39, "downlink mram status (1 byte)\n");
    PVDX_ASSERT_MSG(buf[446] == 0x83 && buf[447] == 0x12 && buf[448] == 0x00 && buf[449] == 0x2A, "downlink newest os error code\n");
    PVDX_ASSERT_MSG(buf[474] == 0x11 && buf[475] == 0x22 && buf[476] == 0x33 && buf[477] == 0x44, "downlink last os error time\n");
    PVDX_ASSERT_MSG(buf[484] == 0xAB && buf[485] == 0xCD, "downlink last os error count (uint16)\n");
    PVDX_ASSERT_MSG(buf[486] == 0x55 && buf[487] == 0x66 && buf[488] == 0x77 && buf[489] == 0x88, "downlink os error total\n");
    // 1.0f and -2.5f
    PVDX_ASSERT_MSG(buf[490] == 0x3F && buf[491] == 0x80 && buf[492] == 0x00 && buf[493] == 0x00, "downlink first thermistor\n");
    PVDX_ASSERT_MSG(buf[502] == 0xC0 && buf[503] == 0x20 && buf[504] == 0x00 && buf[505] == 0x00, "downlink last thermistor\n");
    PVDX_ASSERT_MSG(buf[TELEMETRY_DOWNLINK_SIZE] == 0xEE && buf[sizeof(buf) - 1] == 0xEE, "nothing written past the downlink\n");

    test_log("telemetry downlink rejection tests:\n");
    PVDX_ASSERT_MSG(telemetry_downlink_serialize(&downlink, buf, TELEMETRY_DOWNLINK_SIZE - 1), "too-small buffer rejected\n");
    PVDX_ASSERT_MSG(telemetry_downlink_serialize(NULL, buf, sizeof(buf)) && telemetry_downlink_serialize(&downlink, NULL, sizeof(buf)),
                    "NULL args\n");
}

    // Offsets of fields in a serialized downlink, from the order in telemetry_downlink_serialize()
    #define TEL_OFF_MAG_REGISTERS 21 // revid and bist
    #define TEL_OFF_MAG_RAW 23  // after revid and bist
    #define TEL_OFF_MAG_GAIN 35 // gain-adjusted readings
    #define TEL_OFF_MAGNETORQUER 47
    #define TEL_OFF_PHOTODIODE 59
    #define TEL_OFF_GYRO_RAW 95
    #define TEL_OFF_GYRO_RATE 107
    #define TEL_OFF_CAMERA 119 // last capture succeeded, resolution
    #define TEL_OFF_SBAND 121 // last transmission timestamp
    #define TEL_OFF_EPS 125   // charge, voltage, current, temperature; 4 floats each
    #define TEL_OFF_STATE_HISTORY 189
    #define TEL_OFF_TRANSITION_TIMES 197
    #define TEL_OFF_STATE_INPUTS 229
    #define TEL_OFF_ADCS TEL_DOWNLINK_OFF_ADCS         // 232: position, attitude, gyro bias, covariance diag, opmode, ...
    #define TEL_OFF_ADCS_REJECTS (TEL_OFF_ADCS + 68)   // 300: sensor and orbit checks, 29 bytes
    #define TEL_OFF_COMMANDS TEL_DOWNLINK_OFF_COMMANDS // 345
    #define TEL_OFF_MRAM TEL_DOWNLINK_OFF_MRAM         // 409: status, reflash count, reflash timestamps

// A device's status in a serialized downlink
static tel_device_status_t tel_status_in(const uint8_t *buf, tel_sensor_t sensor) {
    return (tel_device_status_t)((buf[TEL_DOWNLINK_OFF_SENSOR_STATUS + sensor / 4] >> (2 * (sensor % 4))) & 0x03);
}

// Whether the 4 bytes at p are value, big-endian
static bool tel_be32_is(const uint8_t *p, uint32_t value) {
    return p[0] == (uint8_t)(value >> 24) && p[1] == (uint8_t)(value >> 16) && p[2] == (uint8_t)(value >> 8) && p[3] == (uint8_t)value;
}

// Whether the 4 bytes at p are value's IEEE 754 bits, big-endian. Floats are compared bit for bit, never with ==
static bool tel_be_float_is(const uint8_t *p, float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    return tel_be32_is(p, bits);
}

static void tel_collect_and_serialize(tel_downlink_t *downlink, uint8_t *buf) {
    telemetry_collect(downlink);
    PVDX_ASSERT_MSG(!telemetry_downlink_serialize(downlink, buf, TELEMETRY_DOWNLINK_SIZE), "setters: serialize\n");
}

// Every setter the firmware calls, through telemetry_collect() and into the serialized downlink, plus the call sites
// that can run before the scheduler. Runs on the live telemetry cache, so it leaves test values in it
void test_telemetry_setters(void) {
    test_log("----- testing telemetry setters -----\n");

    static tel_downlink_t downlink;
    static uint8_t buf[TELEMETRY_DOWNLINK_SIZE];
    bool ok;

    test_log("telemetry setter tests:\n");
    telemetry_collect(&downlink);
    const tel_boot_data_t original_boot = downlink.boot;
    telemetry_update_boot_data(&(tel_boot_data_t){
        .stage2_slot = 1,
        .repair = BOOT_REPAIR_DONE,
        .blocks_flagged = 0x4000000000000003ULL,
        .blocks_unfixed = 0x4000000000000001ULL,
    });

    // A good gyro read, then a failed one, which must mark it broken but keep the last good rates
    SCH1_result_t gyro = {.Rate1 = {1.0f, -2.5f, 0.15625f}};
    telemetry_update_gyro_data(&gyro);
    telemetry_collect(&downlink);
    PVDX_ASSERT_MSG(downlink.sensor_status.status[TEL_SENSOR_GYRO] == TEL_DEVICE_STATUS_OK, "gyro OK after a good read\n");
    telemetry_update_gyro_data(NULL);

    // Display health from a command's result
    telemetry_update_display_result(SUCCESS);
    telemetry_collect(&downlink);
    ok = downlink.sensor_status.status[TEL_SENSOR_DISPLAY] == TEL_DEVICE_STATUS_OK;
    telemetry_update_display_result(ERROR_TASK_DISABLED);
    telemetry_collect(&downlink);
    ok = ok && downlink.sensor_status.status[TEL_SENSOR_DISPLAY] == TEL_DEVICE_STATUS_DISABLED;
    PVDX_ASSERT_MSG(ok, "display health from command results\n");

    telemetry_update_display_data(TEL_DEVICE_STATUS_BROKEN);
    telemetry_update_uhf_data(TEL_DEVICE_STATUS_OK);

    // Each pack separately; pack 4 doesn't exist, so it must be dropped rather than written past the arrays
    for (uint8_t pack = 0; pack < 4; pack++) {
        telemetry_update_eps_data(pack, 25.0f * (pack + 1), 3.5f + pack, -0.25f * (pack + 1), 20.0f + pack);
    }
    telemetry_update_eps_data(4, 99.0f, 99.0f, 99.0f, 99.0f);
    // A failed read of the third pack, which must mark only it broken and keep its last good reading
    telemetry_update_sensor_status(TEL_SENSOR_BATTERY_3, TEL_DEVICE_STATUS_BROKEN);
    telemetry_update_sensor_status(TEL_SENSOR_COUNT, TEL_DEVICE_STATUS_BROKEN); // not a device: dropped

    // 9 transitions into an 8-entry history: the first falls out, and the newest is first
    for (uint8_t i = 0; i < 9; i++) {
        telemetry_update_state(i, 1000u + i);
    }

    // 17 uplinks into a 16-entry history
    for (uint32_t i = 0; i < 17; i++) {
        telemetry_update_command(0xC0000000u + i);
    }

    static const uint32_t reflash_times[8] = {[7] = 0x01020304};
    telemetry_update_reflashes(3, reflash_times);
    telemetry_update_mram_status(0x39);

    telemetry_update_magnetometer_readings(&(mag_raw_reading_t){.x = 1, .y = -2, .z = 0x12345678},
                                           &(mag_data_t){.x = 1.0f, .y = -2.5f, .z = 0.15625f});
    telemetry_update_magnetorquer_data(&(mag_torque_input_t){.x = 0.5f, .y = -1.0f, .z = 0.25f});

    uint16_t photodiodes[PHD_COUNT];
    for (size_t i = 0; i < PHD_COUNT; i++) {
        photodiodes[i] = (uint16_t)(0x0101u * i + 1);
    }
    // A good read, then a failed one, which must mark them broken but keep the last good codes
    telemetry_update_photodiode_data(photodiodes);
    telemetry_collect(&downlink);
    PVDX_ASSERT_MSG(downlink.sensor_status.status[TEL_SENSOR_PHOTODIODES] == TEL_DEVICE_STATUS_OK, "photodiodes OK after a good read\n");
    telemetry_update_photodiode_data(NULL);

    // Likewise for the thermistors
    static const float thermistors[4] = {1.0f, -2.5f, 0.15625f, 20.0f};
    telemetry_update_thermistor_data(thermistors);
    telemetry_collect(&downlink);
    PVDX_ASSERT_MSG(downlink.sensor_status.status[TEL_SENSOR_THERMISTOR] == TEL_DEVICE_STATUS_OK, "thermistors OK after a good read\n");
    telemetry_update_thermistor_data(NULL);

    // A device check only changes the health, so the timestamp must survive it
    telemetry_update_sband_data(TEL_DEVICE_STATUS_OK, 0xDEADBEEF);
    telemetry_update_sensor_status(TEL_SENSOR_SBAND, TEL_DEVICE_STATUS_BROKEN);

    tel_adcs_data_t adcs = {
        .opmode = TEL_ADCS_OPMODE_DETUMBLE_ONLY,
        .flags = TEL_ADCS_FLAG_POINTING | TEL_ADCS_FLAG_TLE_LOADED,
        .filter_resets = 0x0102,
        .tle_epoch_unix_time = 0xCAFEF00D,
    };
    adcs.position[0] = -2.5f;
    adcs.covariance_diag[5] = 0.15625f;
    adcs.rej_pd_total = 0xABCD;
    adcs.gyro_fail_streak = 0x0007;
    telemetry_update_adcs_data(&adcs);

    // A good capture, then a failed one, which must be what's sent
    telemetry_update_camera_data(SUCCESS, 1);
    telemetry_collect(&downlink);
    PVDX_ASSERT_MSG(downlink.sensor_status.status[TEL_SENSOR_CAMERA] == TEL_DEVICE_STATUS_OK && downlink.camera.last_capture_succeeded,
                    "camera OK after a capture\n");
    telemetry_update_sensor_status(TEL_SENSOR_CAMERA, TEL_DEVICE_STATUS_BROKEN);
    telemetry_collect(&downlink);
    PVDX_ASSERT_MSG(downlink.sensor_status.status[TEL_SENSOR_CAMERA] == TEL_DEVICE_STATUS_BROKEN && downlink.camera.last_capture_succeeded &&
                        downlink.camera.resolution == 1,
                    "camera check only changes its health\n");
    telemetry_update_camera_data(ERROR_SANITY_CHECK_FAILED, 2);

    // Bits 0, 9 and 12
    telemetry_update_state_inputs(&(input_t){.in_sunlight = true, .utc_valid = true, .safe_to_disable_radio = true});

    tel_collect_and_serialize(&downlink, buf);

    PVDX_ASSERT_MSG(buf[0] == 1 && buf[1] == BOOT_REPAIR_DONE && tel_be32_is(&buf[2], 0x40000000u) &&
                        tel_be32_is(&buf[6], 3) && tel_be32_is(&buf[10], 0x40000000u) && tel_be32_is(&buf[14], 1),
                    "boot slot, repair status and masks\n");
    telemetry_update_boot_data(&original_boot); // Keep the real boot record for later beacons.
    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_GYRO) == TEL_DEVICE_STATUS_BROKEN, "gyro broken after a failed read\n");
    PVDX_ASSERT_MSG(tel_be_float_is(&buf[TEL_OFF_GYRO_RATE], 1.0f) && tel_be_float_is(&buf[TEL_OFF_GYRO_RATE + 4], -2.5f) &&
                        tel_be_float_is(&buf[TEL_OFF_GYRO_RATE + 8], 0.15625f),
                    "gyro keeps the last good rates\n");
    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_DISPLAY) == TEL_DEVICE_STATUS_BROKEN, "display health\n");
    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_UHF) == TEL_DEVICE_STATUS_OK, "uhf health\n");

    ok = true;
    for (uint8_t pack = 0; pack < 4; pack++) {
        ok = ok && tel_be_float_is(&buf[TEL_OFF_EPS + 4 * pack], 25.0f * (pack + 1)) &&
            tel_be_float_is(&buf[TEL_OFF_EPS + 16 + 4 * pack], 3.5f + pack) &&
            tel_be_float_is(&buf[TEL_OFF_EPS + 32 + 4 * pack], -0.25f * (pack + 1)) &&
            tel_be_float_is(&buf[TEL_OFF_EPS + 48 + 4 * pack], 20.0f + pack);
    }
    PVDX_ASSERT_MSG(ok, "eps packs, and pack 4 dropped\n");
    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_BATTERY_1) == TEL_DEVICE_STATUS_OK &&
                        tel_status_in(buf, TEL_SENSOR_BATTERY_2) == TEL_DEVICE_STATUS_OK &&
                        tel_status_in(buf, TEL_SENSOR_BATTERY_3) == TEL_DEVICE_STATUS_BROKEN &&
                        tel_status_in(buf, TEL_SENSOR_BATTERY_4) == TEL_DEVICE_STATUS_OK,
                    "eps health per pack\n");

    ok = true;
    for (uint8_t i = 0; i < 8; i++) {
        ok = ok && buf[TEL_OFF_STATE_HISTORY + i] == 8 - i && tel_be32_is(&buf[TEL_OFF_TRANSITION_TIMES + 4 * i], 1008u - i);
    }
    PVDX_ASSERT_MSG(ok, "state history, newest first\n");

    ok = true;
    for (uint8_t i = 0; i < 16; i++) {
        ok = ok && tel_be32_is(&buf[TEL_OFF_COMMANDS + 4 * i], 0xC0000010u - i);
    }
    PVDX_ASSERT_MSG(ok, "command history, newest first\n");

    PVDX_ASSERT_MSG(
        buf[TEL_OFF_MRAM] == 0x39 && tel_be32_is(&buf[TEL_OFF_MRAM + 1], 3) && tel_be32_is(&buf[TEL_OFF_MRAM + 5 + 28], 0x01020304),
        "mram data (status doesn't clear the reflashes)\n");

    PVDX_ASSERT_MSG(tel_be32_is(&buf[TEL_OFF_MAG_RAW], 1) && tel_be32_is(&buf[TEL_OFF_MAG_RAW + 4], 0xFFFFFFFEu) &&
                        tel_be32_is(&buf[TEL_OFF_MAG_RAW + 8], 0x12345678) && tel_be_float_is(&buf[TEL_OFF_MAG_GAIN], 1.0f) &&
                        tel_be_float_is(&buf[TEL_OFF_MAG_GAIN + 4], -2.5f) && tel_be_float_is(&buf[TEL_OFF_MAG_GAIN + 8], 0.15625f),
                    "magnetometer readings\n");
    PVDX_ASSERT_MSG(tel_be_float_is(&buf[TEL_OFF_MAGNETORQUER], 0.5f) && tel_be_float_is(&buf[TEL_OFF_MAGNETORQUER + 4], -1.0f) &&
                        tel_be_float_is(&buf[TEL_OFF_MAGNETORQUER + 8], 0.25f),
                    "magnetorquer duty\n");

    ok = true;
    for (size_t i = 0; i < PHD_COUNT; i++) {
        ok = ok && buf[TEL_OFF_PHOTODIODE + 2 * i] == (uint8_t)(photodiodes[i] >> 8) &&
            buf[TEL_OFF_PHOTODIODE + 2 * i + 1] == (uint8_t)photodiodes[i];
    }
    PVDX_ASSERT_MSG(ok, "photodiode codes, in order\n");

    ok = tel_status_in(buf, TEL_SENSOR_THERMISTOR) == TEL_DEVICE_STATUS_BROKEN;
    for (size_t i = 0; i < 4; i++) {
        ok = ok && tel_be_float_is(&buf[TEL_DOWNLINK_OFF_THERMISTORS + 4 * i], thermistors[i]);
    }
    PVDX_ASSERT_MSG(ok, "thermistors broken, last temperatures kept\n");
    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_PHOTODIODES) == TEL_DEVICE_STATUS_BROKEN, "photodiodes broken after a failed read\n");

    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_SBAND) == TEL_DEVICE_STATUS_BROKEN && tel_be32_is(&buf[TEL_OFF_SBAND], 0xDEADBEEF), "sband data\n");

    // opmode 1, flags 0x11, filter resets 0x0102, TLE epoch, after the 15 floats
    static const uint8_t adcs_tail[] = {0x01, 0x11, 0x01, 0x02, 0xCA, 0xFE, 0xF0, 0x0D};
    PVDX_ASSERT_MSG(tel_be_float_is(&buf[TEL_OFF_ADCS], -2.5f) && tel_be_float_is(&buf[TEL_OFF_ADCS + 56], 0.15625f) &&
                        memcmp(&buf[TEL_OFF_ADCS + 60], adcs_tail, sizeof(adcs_tail)) == 0,
                    "adcs data\n");
    PVDX_ASSERT_MSG(buf[TEL_OFF_ADCS_REJECTS + 16] == 0xAB && buf[TEL_OFF_ADCS_REJECTS + 17] == 0xCD &&
                        buf[TEL_OFF_ADCS_REJECTS + 27] == 0x00 && buf[TEL_OFF_ADCS_REJECTS + 28] == 0x07,
                    "adcs rejects\n");

    // 1.0, -2.5 and 0.15625 dps at 1600 counts per dps
    PVDX_ASSERT_MSG(tel_be32_is(&buf[TEL_OFF_GYRO_RAW], 1600) && tel_be32_is(&buf[TEL_OFF_GYRO_RAW + 4], (uint32_t)-4000) &&
                        tel_be32_is(&buf[TEL_OFF_GYRO_RAW + 8], 250),
                    "gyro raw counts from the rates\n");
    PVDX_ASSERT_MSG(
        tel_status_in(buf, TEL_SENSOR_CAMERA) == TEL_DEVICE_STATUS_BROKEN && buf[TEL_OFF_CAMERA] == TELEMETRY_FALSE && buf[TEL_OFF_CAMERA + 1] == 2,
        "camera broken after a failed capture\n");
    PVDX_ASSERT_MSG(buf[TEL_OFF_STATE_INPUTS] == 0x01 && buf[TEL_OFF_STATE_INPUTS + 1] == 0x12 && buf[TEL_OFF_STATE_INPUTS + 2] == 0x00,
                    "state inputs packed as bits\n");

    test_log("telemetry call site tests:\n");
    // An uplink with no commands (GROUND_CALLSIGN, message size 0, 0 commands, timestamp 0x0A0B0C0D) records its timestamp;
    // one from another callsign doesn't. No commands, so nothing is enqueued before the scheduler starts
    static uint8_t uplink[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0A, 0x0B, 0x0C, 0x0D};
    uplink_commands_dispatch(uplink, sizeof(uplink));
    uplink[0] = 'X';
    uplink[15] = 0xFF;
    uplink_commands_dispatch(uplink, sizeof(uplink));
    tel_collect_and_serialize(&downlink, buf);
    PVDX_ASSERT_MSG(tel_be32_is(&buf[TEL_OFF_COMMANDS], 0x0A0B0C0D) && tel_be32_is(&buf[TEL_OFF_COMMANDS + 4], 0xC0000010u),
                    "uplink timestamp recorded, rejected uplink not\n");

    // Re-running a device check publishes its result. Each starts from a value the check can never publish, so a check
    // that didn't publish fails. UHF isn't re-checked: that would reset the radio
    telemetry_update_mram_status(0xFF);
    telemetry_update_display_data(TEL_DEVICE_STATUS_DISABLED);
    uncheck_device(MRAM_ID);
    bool mram_okay = check_device(MRAM_ID);
    uncheck_device(DISPLAY_ID);
    bool display_okay = check_device(DISPLAY_ID);
    telemetry_update_magnetometer_registers(0xFF, 0x01); // 0x01: a BIST read always has STE (bit 7) set
    uncheck_device(MAGNETOMETER_ID);
    bool magnetometer_okay = check_device(MAGNETOMETER_ID);
    tel_collect_and_serialize(&downlink, buf);
    // All three MRAMs OK is 0b010101: each chip's state in its own 2 bits
    PVDX_ASSERT_MSG(buf[TEL_OFF_MRAM] != 0xFF && (buf[TEL_OFF_MRAM] == 0x15) == mram_okay && tel_be32_is(&buf[TEL_OFF_MRAM + 1], 3),
                    "mram check publishes status, keeps reflashes\n");
    PVDX_ASSERT_MSG(tel_status_in(buf, TEL_SENSOR_DISPLAY) == (display_okay ? TEL_DEVICE_STATUS_OK : TEL_DEVICE_STATUS_BROKEN),
                    "display check publishes health\n");
    // A magnetometer that answered ran the self test, whose result has STE and the BW/BP settings in its low bits
    PVDX_ASSERT_MSG(buf[TEL_OFF_MAG_REGISTERS] == (magnetometer_okay ? RM3100_REVID_VALUE : 0) &&
                        (magnetometer_okay ? (buf[TEL_OFF_MAG_REGISTERS + 1] & 0x8F) == 0x8F
                                           : buf[TEL_OFF_MAG_REGISTERS + 1] == 0),
                    "magnetometer check publishes REVID and BIST\n");
}

// Code packing, counting, eviction, boot aging, and the log reaching telemetry_collect(). Clears the live log
void test_error_log(void) {
    test_log("----- testing error log -----\n");

    const uint32_t code = ERROR_CODE(ERROR_LEVEL_FATAL, ERROR_I2C_FAILED);
    const uint32_t code_line = __LINE__ - 1;
    PVDX_ASSERT_MSG(code >> 31 == ERROR_LEVEL_FATAL, "error code level\n");
    PVDX_ASSERT_MSG(((code >> 24) & 0x7F) == ERROR_I2C_FAILED, "error code detail\n");
    PVDX_ASSERT_MSG(((code >> 16) & 0xFF) != ERROR_FILE_ID_UNKNOWN, "error code file ID\n");
    PVDX_ASSERT_MSG((code & 0xFFFF) == code_line, "error code line\n");

    const uint32_t warnings[] = {0x00FE0001, 0x00FE0002, 0x00FE0003, 0x00FE0004};
    const uint32_t fatal_code = 0x80FE0005;
    error_log_t log;

    error_log_clear();
    error_log_record(warnings[0]);
    error_log_record(warnings[1]);
    error_log_record(warnings[0]);
    error_log_snapshot(&log);
    PVDX_ASSERT_MSG(log.codes[0] == warnings[0] && log.counts[0] == 2 && log.codes[1] == warnings[1] && log.counts[1] == 1,
                    "error log counts repeats and moves them to the front\n");
    PVDX_ASSERT_MSG(log.total == 3 && log.codes[2] == 0, "error log total, and empty entries are zero\n");

    error_log_record(fatal_code);
    for (size_t i = 0; i < ERROR_LOG_LENGTH; i++) {
        error_log_record(warnings[i]);
    }
    error_log_snapshot(&log);
    PVDX_ASSERT_MSG(log.codes[0] == warnings[3] && log.codes[ERROR_LOG_LENGTH - 1] == fatal_code, "error log evicts warnings before fatals\n");

    error_log_init(); // as at the next boot
    error_log_record(warnings[3]);
    error_log_snapshot(&log);
    PVDX_ASSERT_MSG(log.codes[0] == warnings[3] && log.times[0] >> ERROR_BOOTS_AGO_SHIFT == 0 && log.counts[0] == 1,
                    "error log starts a new entry for a code seen last boot\n");
    PVDX_ASSERT_MSG(log.codes[1] == warnings[3] && log.times[1] >> ERROR_BOOTS_AGO_SHIFT == 1, "error log ages entries at boot\n");
    PVDX_ASSERT_MSG(log.codes[ERROR_LOG_LENGTH - 1] == fatal_code, "error log keeps last boot's fatal\n");

    const uint32_t warning_line = __LINE__ + 1;
    warning_detail(ERROR_BAD_ARGS, "error log test warning (expected)\n");
    static tel_downlink_t downlink;
    telemetry_collect(&downlink);
    const uint32_t newest = downlink.os_errors.codes[0];
    PVDX_ASSERT_MSG(newest >> 31 == ERROR_LEVEL_WARNING && ((newest >> 24) & 0x7F) == ERROR_BAD_ARGS && (newest & 0xFFFF) == warning_line,
                    "warning_detail() reaches telemetry\n");
}

void test_uplink_parse(void) {
    test_log("----- testing uplink parse -----\n");

    // Uplinks below were generated with Python's struct module, independently of uplink_parse.c.
    // Each is an uplink file as CFDP hands it over (no SPP headers), with a preamble with callsign GROUND_CALLSIGN and
    // timestamp 0x01020304

    // Seven commands: take IV curve with sampling resolution 64, kepler coefficients {97.5, 120.25, 2^-10, -45.5, 270,
    // 15.0625}, ADCS parameters (epoch JD 2461357.25, {3.75, -0.5, 0.15625, 1, -2.5, 15.0625}, B* 2^-13), enable device 8
    // (display), reboot 1, send photo -2, transmit on/off 0
    uint8_t multi[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x73, 0x00, 0x07, 0x01, 0x02, 0x03, 0x04, 0x00, 0x02, 0x00,
                       0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x40, 0x00, 0x08, 0x00, 0x00, 0x00, 0x18, 0x42, 0xC3, 0x00, 0x00, 0x42, 0xF0,
                       0x80, 0x00, 0x3A, 0x80, 0x00, 0x00, 0xC2, 0x36, 0x00, 0x00, 0x43, 0x87, 0x00, 0x00, 0x41, 0x71, 0x00, 0x00, 0x00,
                       0x0B, 0x00, 0x00, 0x00, 0x24, 0x41, 0x42, 0xC7, 0x56, 0xA0, 0x00, 0x00, 0x00, 0x40, 0x70, 0x00, 0x00, 0xBF, 0x00,
                       0x00, 0x00, 0x3E, 0x20, 0x00, 0x00, 0x3F, 0x80, 0x00, 0x00, 0xC0, 0x20, 0x00, 0x00, 0x41, 0x71, 0x00, 0x00, 0x39,
                       0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x08, 0x01, 0x00, 0x05, 0x00, 0x00, 0x00, 0x01, 0x01,
                       0x00, 0x07, 0x00, 0x00, 0x00, 0x04, 0xFF, 0xFF, 0xFF, 0xFE, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00};
    static uplink_packet_t packet; // static so it doesn't use up the test's stack
    bool err;

    test_log("uplink parse test:\n");
    err = uplink_packet_parse(&packet, multi, sizeof(multi));
    PVDX_ASSERT_MSG(!err, "multi parse\n");
    PVDX_ASSERT_MSG(memcmp(packet.callsign, GROUND_CALLSIGN, CALLSIGN_LENGTH) == 0, "multi callsign\n");
    PVDX_ASSERT_MSG(packet.message_size == sizeof(multi) - UPLINK_PREAMBLE_SIZE, "multi message_size excludes preamble\n");
    PVDX_ASSERT_MSG(packet.n_cmds == 7, "multi n_cmds\n");
    PVDX_ASSERT_MSG(packet.timestamp == 0x01020304, "multi timestamp\n");

    uplink_parsed_cmd_t *cmd = packet.cmds;
    PVDX_ASSERT_MSG(cmd[0].type == TAKE_IV_CURVE && cmd[0].args.iv_sampling_resolution == 64, "multi take IV curve\n");
    PVDX_ASSERT_MSG(cmd[0].data == &multi[22] && cmd[0].data_size == 4, "multi IV curve data points into the input\n");

    PVDX_ASSERT_MSG(cmd[1].type == SET_KEPLER_COEFF, "multi kepler type\n");
    PVDX_ASSERT_MSG(same_float(cmd[1].args.kepler_coefficients[0], 97.5f) && same_float(cmd[1].args.kepler_coefficients[1], 120.25f) &&
                        same_float(cmd[1].args.kepler_coefficients[2], 0.0009765625f) &&
                        same_float(cmd[1].args.kepler_coefficients[3], -45.5f) && same_float(cmd[1].args.kepler_coefficients[4], 270.0f) &&
                        same_float(cmd[1].args.kepler_coefficients[5], 15.0625f),
                    "multi kepler coefficients\n");

    uplink_adcs_parameters_t *adcs = &cmd[2].args.adcs_parameters;
    const double expected_epoch_jd = 2461357.25;
    PVDX_ASSERT_MSG(cmd[2].type == ADCS_UPDATE_PARAMS && memcmp(&adcs->epoch_jd, &expected_epoch_jd, sizeof(double)) == 0,
                    "multi adcs epoch\n");
    PVDX_ASSERT_MSG(same_float(adcs->inclination, 3.75f) && same_float(adcs->raan, -0.5f) && same_float(adcs->eccentricity, 0.15625f) &&
                        same_float(adcs->argument_of_perigee, 1.0f) && same_float(adcs->mean_anomaly, -2.5f) &&
                        same_float(adcs->mean_motion, 15.0625f) && same_float(adcs->bstar, 0.0001220703125f),
                    "multi adcs parameters\n");

    PVDX_ASSERT_MSG(
        cmd[3].type == ENABLE_DISABLE_DEVICE && cmd[3].args.device_state.device == DISPLAY_ID && cmd[3].args.device_state.enabled,
        "multi enable/disable device\n");
    PVDX_ASSERT_MSG(cmd[4].type == REBOOT && cmd[4].args.reboot == 1, "multi reboot\n");
    PVDX_ASSERT_MSG(cmd[5].type == SEND_PHOTO && cmd[5].args.photo_count == -2, "multi send photo (negative)\n");
    PVDX_ASSERT_MSG(cmd[6].type == TRANSMIT_ON_OFF && cmd[6].data_size == 1 && cmd[6].args.transmit == 0, "multi transmit on/off\n");

    // Bytes after the end given by message_size are ignored
    uint8_t padded[sizeof(multi) + 4] = {0};
    memcpy(padded, multi, sizeof(multi));
    PVDX_ASSERT_MSG(!uplink_packet_parse(&packet, padded, sizeof(padded)), "trailing bytes accepted\n");

    // No commands at all
    uint8_t empty[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04};
    err = uplink_packet_parse(&packet, empty, sizeof(empty));
    PVDX_ASSERT_MSG(!err && packet.n_cmds == 0, "no commands\n");

    // One set unix time command, 1795000000
    uint8_t unix_time[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x0A, 0x00, 0x01, 0x01,
                           0x02, 0x03, 0x04, 0x00, 0x09, 0x00, 0x00, 0x00, 0x04, 0x6A, 0xFD, 0x86, 0xC0};
    err = uplink_packet_parse(&packet, unix_time, sizeof(unix_time));
    PVDX_ASSERT_MSG(!err && packet.cmds[0].type == SET_UNIX_TIME && packet.cmds[0].args.unix_time == 1795000000u, "unix time\n");

    // One set ADCS opmode command, detumble only (1)
    uint8_t opmode[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x08, 0x00, 0x01,
                        0x01, 0x02, 0x03, 0x04, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01};
    err = uplink_packet_parse(&packet, opmode, sizeof(opmode));
    PVDX_ASSERT_MSG(!err && packet.cmds[0].type == SET_ADCS_OP_MODE && packet.cmds[0].args.adcs_op_mode == TEL_ADCS_OPMODE_DETUMBLE_ONLY,
                    "adcs opmode\n");
    opmode[sizeof(opmode) - 1] = TEL_ADCS_OPMODE_COUNT;
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, opmode, sizeof(opmode)), "unknown adcs opmode rejected\n");

    // One set power mode command, FORCE_HIGH (2)
    uint8_t pwr_mode[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x08, 0x00, 0x01,
                          0x01, 0x02, 0x03, 0x04, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02};
    err = uplink_packet_parse(&packet, pwr_mode, sizeof(pwr_mode));
    PVDX_ASSERT_MSG(!err && packet.cmds[0].type == SET_PWR_MODE && packet.cmds[0].args.power_mode == FORCE_HIGH, "power mode\n");
    pwr_mode[sizeof(pwr_mode) - 1] = NUM_POWER_OVERRIDES;
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, pwr_mode, sizeof(pwr_mode)), "unknown power mode rejected\n");

    // One send IV curve command, whose one byte of data has no meaning
    uint8_t send_iv[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x07, 0x00, 0x01,
                         0x01, 0x02, 0x03, 0x04, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00};
    err = uplink_packet_parse(&packet, send_iv, sizeof(send_iv));
    PVDX_ASSERT_MSG(!err && packet.cmds[0].type == SEND_IV_CURVE && packet.cmds[0].data_size == 1, "send IV curve\n");

    // One update display command with an 8192-byte bitmap. Only the headers were generated; the bitmap is filled in here
    test_log("uplink display test:\n");
    uint8_t display_header[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x20, 0x06, 0x00,
                                0x01, 0x01, 0x02, 0x03, 0x04, 0x00, 0x01, 0x00, 0x00, 0x20, 0x00};
    static uint8_t display[sizeof(display_header) + UPLINK_DISPLAY_BITMAP_SIZE];
    memcpy(display, display_header, sizeof(display_header));
    for (size_t i = sizeof(display_header); i < sizeof(display); i++) {
        display[i] = (uint8_t)(i * 7);
    }
    PVDX_ASSERT_MSG(sizeof(display) <= CFDP_FILE_BUFF_SZ, "display uplink fits in the CFDP file buffer\n");
    err = uplink_packet_parse(&packet, display, sizeof(display));
    PVDX_ASSERT_MSG(!err, "display parse\n");
    PVDX_ASSERT_MSG(packet.cmds[0].type == UPDATE_DISPLAY, "display type\n");
    PVDX_ASSERT_MSG(packet.cmds[0].data == &display[sizeof(display_header)], "display bitmap points into the input\n");
    PVDX_ASSERT_MSG(packet.cmds[0].data_size == UPLINK_DISPLAY_BITMAP_SIZE, "display bitmap size\n");

    test_log("uplink rejection tests:\n");
    uint8_t bad[sizeof(multi)];

    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, multi, sizeof(multi) - 1), "shorter than message size\n");
    PVDX_ASSERT_MSG(uplink_packet_parse(NULL, multi, sizeof(multi)) && uplink_packet_parse(&packet, NULL, sizeof(multi)), "NULL args\n");

    memcpy(bad, multi, sizeof(multi));
    bad[5] = 'X'; // last callsign character, which the old parser skipped
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad, sizeof(bad)), "wrong callsign rejected\n");

    memcpy(bad, multi, sizeof(multi));
    bad[9] += 1; // message size one too big
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad, sizeof(bad)), "message size past the end rejected\n");

    memcpy(bad, multi, sizeof(multi));
    bad[11] = 8; // one more command than there is
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad, sizeof(bad)), "too many commands for uplink rejected\n");

    memcpy(bad, multi, sizeof(multi));
    bad[11] = 6; // one less command than there is, so the last one is left over
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad, sizeof(bad)), "left over bytes rejected\n");

    memcpy(bad, multi, sizeof(multi));
    bad[11] = UPLINK_MAX_CMDS + 1;
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad, sizeof(bad)), "more than max commands rejected\n");

    memcpy(bad, multi, sizeof(multi));
    bad[17] = UPLINK_CMD_COUNT; // take IV curve command becomes an unknown command
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad, sizeof(bad)), "unknown command rejected\n");

    // Preamble cut off after the message size
    uint8_t short_preamble[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x00};
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, short_preamble, sizeof(short_preamble)), "short preamble rejected\n");

    // Take IV curve command with 2 bytes of data instead of 4
    uint8_t bad_size[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x08, 0x00, 0x01,
                          0x01, 0x02, 0x03, 0x04, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00, 0x40};
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad_size, sizeof(bad_size)), "wrong command data size rejected\n");

    // Enable device 12, which is NUM_DEVICES
    uint8_t bad_device[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x09, 0x00, 0x01, 0x01,
                            0x02, 0x03, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x0C, 0x01};
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad_device, sizeof(bad_device)), "unknown device rejected\n");

    // Device 8 (display) set to state 2, which is neither enabled nor disabled
    uint8_t bad_device_state[] = {GROUND_CALLSIGN_BYTES, 0x00, 0x00, 0x00, 0x09, 0x00, 0x01, 0x01,
                                  0x02, 0x03, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x08, 0x02};
    PVDX_ASSERT_MSG(uplink_packet_parse(&packet, bad_device_state, sizeof(bad_device_state)), "unknown device state rejected\n");
}

    // Tests that the hard float ABI works: FPU arithmetic, float args/returns passed in s registers, and libm calls.
    // Operands are volatile and the helpers are noinline so the compiler can't constant fold the work away.
    #define FLOAT_EPS 1e-5f
static bool float_close(float a, float b) {
    return fabsf(a - b) < FLOAT_EPS;
}

__attribute__((noinline)) static float float_mul_add(float a, float b, float c) {
    return a * b + c;
}

// Mixes int and float args so the ints go in r registers and the floats in s registers
__attribute__((noinline)) static float float_scale_sum(int n, float x, int m, float y) {
    return (float)n * x + (float)m * y;
}

// More float args than the 16 s registers, so the last ones are passed on the stack
__attribute__((noinline)) static float float_sum18(float a0, float a1, float a2, float a3, float a4, float a5, float a6, float a7, float a8,
                                                   float a9, float a10, float a11, float a12, float a13, float a14, float a15, float a16,
                                                   float a17) {
    return a0 + a1 + a2 + a3 + a4 + a5 + a6 + a7 + a8 + a9 + a10 + a11 + a12 + a13 + a14 + a15 + a16 + a17;
}

__attribute__((noinline)) static void float_vec_scale(float *v, int len, float k) {
    for (int i = 0; i < len; i++) {
        v[i] *= k;
    }
}

// The ground's power override against the battery level, through the real transition functions. FORCE_HIGH's expiry is
// timed by the task manager, which doesn't run before the scheduler starts, so it isn't covered here
void test_states_power(void) {
    test_log("----- testing state machine power override -----\n");
    init_states();
    const transition_checker_t idle = mission_states[STATE_IDLE].fetch_next_state;
    const transition_checker_t low_power = mission_states[STATE_LOW_POWER_IDLE].fetch_next_state;
    // Battery levels either side of LOW_BATTERY_LEVEL and RECOVERED_BATTERY_LEVEL in states.c
    const input_t low = {.battery_level = 0.0f};
    const input_t full = {.battery_level = 1.0f};

    input_t in = low;
    PVDX_ASSERT_MSG(idle(&in) == STATE_LOW_POWER_IDLE && low_power(&in) == STATE_LOW_POWER_IDLE, "AUTO: low battery -> low power\n");
    in = full;
    PVDX_ASSERT_MSG(idle(&in) == STATE_IDLE && low_power(&in) == STATE_IDLE, "AUTO: full battery -> idle\n");

    in = full;
    in.power_state_override = FORCE_LOW;
    PVDX_ASSERT_MSG(idle(&in) == STATE_LOW_POWER_IDLE && low_power(&in) == STATE_LOW_POWER_IDLE, "FORCE_LOW: low power, battery full\n");

    in = low;
    in.power_state_override = FORCE_HIGH;
    PVDX_ASSERT_MSG(low_power(&in) == STATE_IDLE && idle(&in) == STATE_IDLE, "FORCE_HIGH: out of low power, battery low\n");
    in.uhf_pass_pending = true;
    PVDX_ASSERT_MSG(idle(&in) == STATE_UHF_PASS, "FORCE_HIGH: pass taken with the battery low\n");
    in.power_state_override = AUTO;
    PVDX_ASSERT_MSG(idle(&in) == STATE_LOW_POWER_IDLE, "AUTO: no pass with the battery low\n");
}

    #ifdef TEST_STATES
    /* ---------- STATE MACHINE TRANSITIONS ----------
     * Each state's fetch_next_state is a pure function of input_t, so it is tested directly: a table of hand-picked cases,
     * then a sweep over every combination of the inputs the transitions read, checking rules that must always hold.
     * Carrying a transition out (task enable/disable, on_enter) needs the scheduler and is not covered here.
     * The table is const, so it lives in flash, and each check is one call site, which keeps the test image small.
     */

        #define TC_BATTERY_OK .battery_level = 1.0f  // above RECOVERED_BATTERY_LEVEL
        #define TC_BATTERY_LOW .battery_level = 0.0f // below LOW_BATTERY_LEVEL

typedef struct {
    const char *name;
    state_id_t from;
    input_t in;
    state_id_t expect;
} transition_case_t;

static const transition_case_t transition_cases[] = {
    // IDLE: power, then UHF, then S-band, then picture, then perovskite, then reflash
    {"idle: dark, nothing pending", STATE_IDLE, {TC_BATTERY_OK}, STATE_IDLE},
    {"idle: low battery beats a uhf pass", STATE_IDLE, {TC_BATTERY_LOW, .uhf_pass_pending = true}, STATE_LOW_POWER_IDLE},
    {"idle: uhf pass beats a picture", STATE_IDLE, {TC_BATTERY_OK, .uhf_pass_pending = true, .in_sunlight = true}, STATE_UHF_PASS},
    {"idle: sband pass beats a picture", STATE_IDLE, {TC_BATTERY_OK, .sband_pass_pending = true, .in_sunlight = true}, STATE_SBAND_PASS},
    {"idle: picture beats perovskite", STATE_IDLE, {TC_BATTERY_OK, .in_sunlight = true}, STATE_PICTURE_CAPTURE},
    {"idle: sweep an hour after the last in sunlight",
     STATE_IDLE,
     {TC_BATTERY_OK, .in_sunlight = true, .photo_taken_for_downlink = true,
      .current_tick = STATE_S_TO_TICKS(PEROVSKITE_SUNLIGHT_INTERVAL_S)},
     STATE_PEROVSKITE_CAPTURE},
    {"idle: no sweep before the hour in sunlight",
     STATE_IDLE,
     {TC_BATTERY_OK, .in_sunlight = true, .photo_taken_for_downlink = true,
      .current_tick = STATE_S_TO_TICKS(PEROVSKITE_SUNLIGHT_INTERVAL_S) - 1},
     STATE_IDLE},
    {"idle: no sweep after only an hour in darkness",
     STATE_IDLE,
     {TC_BATTERY_OK, .current_tick = STATE_S_TO_TICKS(PEROVSKITE_SUNLIGHT_INTERVAL_S)},
     STATE_IDLE},
    {"idle: sweep four hours after the last in darkness",
     STATE_IDLE,
     {TC_BATTERY_OK, .current_tick = STATE_S_TO_TICKS(PEROVSKITE_ECLIPSE_INTERVAL_S)},
     STATE_PEROVSKITE_CAPTURE},
    {"idle: a failed sweep isn't retried before the next is due",
     STATE_IDLE,
     {TC_BATTERY_OK, .in_sunlight = true, .photo_taken_for_downlink = true, .last_perovskite_tick = 1000,
      .current_tick = 1000 + STATE_S_TO_TICKS(PEROVSKITE_SUNLIGHT_INTERVAL_S) - 1},
     STATE_IDLE},
    {"idle: sweep due across tick wraparound",
     STATE_IDLE,
     {TC_BATTERY_OK, .in_sunlight = true, .photo_taken_for_downlink = true, .last_perovskite_tick = (TickType_t)-10,
      .current_tick = STATE_S_TO_TICKS(PEROVSKITE_SUNLIGHT_INTERVAL_S) - 10},
     STATE_PEROVSKITE_CAPTURE},
    {"idle: perovskite beats a due reflash",
     STATE_IDLE,
     {TC_BATTERY_OK, .in_sunlight = true, .photo_taken_for_downlink = true, .current_tick = pdMS_TO_TICKS(REFLASH_INTERVAL_MS) + 1},
     STATE_PEROVSKITE_CAPTURE},
    {"idle: sweeps even with earlier sweeps not yet downlinked",
     STATE_IDLE,
     {TC_BATTERY_OK, .in_sunlight = true, .photo_taken_for_downlink = true, .perovskite_data_ready_for_downlink = true,
      .current_tick = STATE_S_TO_TICKS(PEROVSKITE_SUNLIGHT_INTERVAL_S)},
     STATE_PEROVSKITE_CAPTURE},
    {"idle: reflash once the interval has passed",
     STATE_IDLE,
     {TC_BATTERY_OK, .current_tick = pdMS_TO_TICKS(REFLASH_INTERVAL_MS) + 1},
     STATE_REFLASH},
    {"idle: no reflash at exactly the interval",
     STATE_IDLE,
     {TC_BATTERY_OK, .current_tick = pdMS_TO_TICKS(REFLASH_INTERVAL_MS)},
     STATE_IDLE},
    {"idle: reflash due across tick wraparound",
     STATE_IDLE,
     {TC_BATTERY_OK, .last_reflash_tick = (TickType_t)-10, .current_tick = pdMS_TO_TICKS(REFLASH_INTERVAL_MS) - 9},
     STATE_REFLASH},
    {"idle: reflash not due across tick wraparound",
     STATE_IDLE,
     {TC_BATTERY_OK, .last_reflash_tick = (TickType_t)-10, .current_tick = 5},
     STATE_IDLE},

    // TAKE_PHOTO override (photo_taken_for_downlink set, so only the override can start a picture)
    {"idle: override with no time -> picture",
     STATE_IDLE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true, .override_photo_time = 0, .utc_valid = true,
      .current_utc = 1000},
     STATE_PICTURE_CAPTURE},
    {"idle: override before its time waits",
     STATE_IDLE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true, .override_photo_time = 2000, .utc_valid = true,
      .current_utc = 1000},
     STATE_IDLE},
    {"idle: override at its time -> picture",
     STATE_IDLE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true, .override_photo_time = 2000, .utc_valid = true,
      .current_utc = 2000},
     STATE_PICTURE_CAPTURE},
    {"idle: override with UTC unknown -> picture now",
     STATE_IDLE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true, .override_photo_time = 2000, .utc_valid = false},
     STATE_PICTURE_CAPTURE},

    // LOW_POWER_IDLE (the ground's overrides are covered by test_states_power)
    {"low power: stays with the battery low", STATE_LOW_POWER_IDLE, {TC_BATTERY_LOW}, STATE_LOW_POWER_IDLE},
    {"low power: recovered battery -> idle", STATE_LOW_POWER_IDLE, {TC_BATTERY_OK}, STATE_IDLE},

    // Passes: switch straight to the other pass type, never through IDLE; only an S-band pass ends on low power
    {"uhf: stays while the pass is pending", STATE_UHF_PASS, {TC_BATTERY_OK, .uhf_pass_pending = true}, STATE_UHF_PASS},
    {"uhf: pass over -> idle", STATE_UHF_PASS, {TC_BATTERY_OK}, STATE_IDLE},
    {"uhf: switches straight to sband", STATE_UHF_PASS, {TC_BATTERY_OK, .sband_pass_pending = true}, STATE_SBAND_PASS},
    {"uhf: low battery does not end a uhf pass", STATE_UHF_PASS, {TC_BATTERY_LOW, .uhf_pass_pending = true}, STATE_UHF_PASS},
    {"sband: stays while the pass is pending", STATE_SBAND_PASS, {TC_BATTERY_OK, .sband_pass_pending = true}, STATE_SBAND_PASS},
    {"sband: pass over -> idle", STATE_SBAND_PASS, {TC_BATTERY_OK}, STATE_IDLE},
    {"sband: switches straight to uhf", STATE_SBAND_PASS, {TC_BATTERY_OK, .uhf_pass_pending = true}, STATE_UHF_PASS},
    {"sband: low battery ends the pass", STATE_SBAND_PASS, {TC_BATTERY_LOW, .sband_pass_pending = true}, STATE_LOW_POWER_IDLE},
    {"sband: FORCE_HIGH keeps it going on a low battery",
     STATE_SBAND_PASS,
     {TC_BATTERY_LOW, .sband_pass_pending = true, .power_state_override = FORCE_HIGH},
     STATE_SBAND_PASS},

    // PICTURE_CAPTURE
    {"picture: waits for the photo", STATE_PICTURE_CAPTURE, {TC_BATTERY_OK, .in_sunlight = true}, STATE_PICTURE_CAPTURE},
    {"picture: photo taken -> idle", STATE_PICTURE_CAPTURE, {TC_BATTERY_OK, .photo_taken_for_downlink = true}, STATE_IDLE},
    {"picture: waits for the override to clear",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true},
     STATE_PICTURE_CAPTURE},
    // Every exit goes back to IDLE (hub and spoke), which then goes to low power or the pass
    {"picture: low battery -> idle", STATE_PICTURE_CAPTURE, {TC_BATTERY_LOW, .in_sunlight = true}, STATE_IDLE},
    {"picture: uhf pass -> idle", STATE_PICTURE_CAPTURE, {TC_BATTERY_OK, .in_sunlight = true, .uhf_pass_pending = true}, STATE_IDLE},
    {"picture: sband pass -> idle", STATE_PICTURE_CAPTURE, {TC_BATTERY_OK, .in_sunlight = true, .sband_pass_pending = true}, STATE_IDLE},
    {"picture: a pass ends a waiting override",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true, .uhf_pass_pending = true},
     STATE_IDLE},
    {"picture: FORCE_HIGH keeps it going on a low battery",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_LOW, .in_sunlight = true, .power_state_override = FORCE_HIGH},
     STATE_PICTURE_CAPTURE},
    {"picture: FORCE_LOW -> idle",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .in_sunlight = true, .power_state_override = FORCE_LOW},
     STATE_IDLE},
    {"picture: still waiting before the timeout",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .in_sunlight = true, .current_tick = pdMS_TO_TICKS(PICTURE_CAPTURE_TIMEOUT_MS) - 1},
     STATE_PICTURE_CAPTURE},
    {"picture: timeout -> idle",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .in_sunlight = true, .current_tick = pdMS_TO_TICKS(PICTURE_CAPTURE_TIMEOUT_MS)},
     STATE_IDLE},
    {"picture: timeout across tick wraparound",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .in_sunlight = true, .last_transition_tick = (TickType_t)-10,
      .current_tick = pdMS_TO_TICKS(PICTURE_CAPTURE_TIMEOUT_MS) - 10},
     STATE_IDLE},
    {"picture: timeout also ends a waiting override",
     STATE_PICTURE_CAPTURE,
     {TC_BATTERY_OK, .photo_taken_for_downlink = true, .override_take_photo = true,
      .current_tick = pdMS_TO_TICKS(PICTURE_CAPTURE_TIMEOUT_MS)},
     STATE_IDLE},

    // PEROVSKITE_CAPTURE
    // PEROVSKITE_CAPTURE: waits for perovskite_capture_on_enter's start update (last_perovskite_tick ==
    // last_transition_tick), then for the perovskite task to report the sweep finished, saved or not
    {"perovskite: waits for its start update",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_perovskite_tick = 50, .current_tick = 200},
     STATE_PEROVSKITE_CAPTURE},
    {"perovskite: start update lost -> idle",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_perovskite_tick = 50,
      .current_tick = 100 + pdMS_TO_TICKS(PEROVSKITE_START_TIMEOUT_MS)},
     STATE_IDLE},
    {"perovskite: stays while sweeping",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_perovskite_tick = 100, .current_tick = 200, .perovskite_sweep_in_progress = true},
     STATE_PEROVSKITE_CAPTURE},
    {"perovskite: sweep finished (saved or not) -> idle",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_perovskite_tick = 100, .current_tick = 200},
     STATE_IDLE},
    {"perovskite: unsent sweeps don't end it",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .perovskite_sweep_in_progress = true, .perovskite_data_ready_for_downlink = true},
     STATE_PEROVSKITE_CAPTURE},
    {"perovskite: uhf pass ends the sweep",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .in_sunlight = true, .perovskite_sweep_in_progress = true, .uhf_pass_pending = true},
     STATE_IDLE},
    {"perovskite: sband pass ends the sweep",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .in_sunlight = true, .perovskite_sweep_in_progress = true, .sband_pass_pending = true},
     STATE_IDLE},
    {"perovskite: low battery ends the sweep",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_LOW, .perovskite_sweep_in_progress = true},
     STATE_IDLE},
    {"perovskite: FORCE_HIGH keeps it going on a low battery",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_LOW, .perovskite_sweep_in_progress = true, .power_state_override = FORCE_HIGH},
     STATE_PEROVSKITE_CAPTURE},
    {"perovskite: sweeping before the timeout",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .perovskite_sweep_in_progress = true, .current_tick = pdMS_TO_TICKS(PEROVSKITE_CAPTURE_TIMEOUT_MS) - 1},
     STATE_PEROVSKITE_CAPTURE},
    {"perovskite: timeout -> idle",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .perovskite_sweep_in_progress = true, .current_tick = pdMS_TO_TICKS(PEROVSKITE_CAPTURE_TIMEOUT_MS)},
     STATE_IDLE},
    {"perovskite: timeout across tick wraparound",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .perovskite_sweep_in_progress = true, .last_transition_tick = (TickType_t)-10, .last_perovskite_tick = (TickType_t)-10,
      .current_tick = pdMS_TO_TICKS(PEROVSKITE_CAPTURE_TIMEOUT_MS) - 10},
     STATE_IDLE},
    {"perovskite: before the timeout across tick wraparound",
     STATE_PEROVSKITE_CAPTURE,
     {TC_BATTERY_OK, .perovskite_sweep_in_progress = true, .last_transition_tick = (TickType_t)-10, .last_perovskite_tick = (TickType_t)-10,
      .current_tick = pdMS_TO_TICKS(PEROVSKITE_CAPTURE_TIMEOUT_MS) - 11},
     STATE_PEROVSKITE_CAPTURE},

    // REFLASH: waits for reflash_on_enter's start update (last_reflash_tick == last_transition_tick), then for completion
    {"reflash: waits for its start update",
     STATE_REFLASH,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_reflash_tick = 50,
      .current_tick = 100 + pdMS_TO_TICKS(REFLASH_START_TIMEOUT_MS) - 1},
     STATE_REFLASH},
    {"reflash: start update lost -> idle",
     STATE_REFLASH,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_reflash_tick = 50, .current_tick = 100 + pdMS_TO_TICKS(REFLASH_START_TIMEOUT_MS)},
     STATE_IDLE},
    {"reflash: in progress",
     STATE_REFLASH,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_reflash_tick = 100, .current_tick = 200, .reflash_in_progress = true},
     STATE_REFLASH},
    {"reflash: done -> idle",
     STATE_REFLASH,
     {TC_BATTERY_OK, .last_transition_tick = 100, .last_reflash_tick = 100, .current_tick = 200},
     STATE_IDLE},

    // FIRST_BOOT has no transitions of its own yet
    {"first boot -> idle", STATE_FIRST_BOOT, {TC_BATTERY_OK}, STATE_IDLE},
};

        #undef TC_BATTERY_OK
        #undef TC_BATTERY_LOW

// Every state has a transition function, and lists only tasks the state machine controls, including the always-on ones
static bool test_states_table(void) {
    bool all_have_checkers = true;
    uint32_t uncontrolled = 0, missing_always_on = 0;
    for (state_id_t state = 0; state < NUM_STATES; state++) {
        if (mission_states[state].fetch_next_state == NULL) {
            test_log("  state %d has no fetch_next_state\n", state);
            all_have_checkers = false;
        }
        bool fuel_gauge = false, adcs = false, uhf_radio = false;
        for (size_t i = 0; i < MAX_ENABLED_TASKS; i++) {
            const pvdx_task_t *const p_task = mission_states[state].enabled_tasks[i];
            if (p_task == NULL) {
                continue;
            }
            if (p_task->task_type != SENSOR && p_task->task_type != ACTUATOR) {
                test_log("  state %d lists %s, which the state machine does not control\n", state, p_task->name);
                uncontrolled++;
            }
            fuel_gauge |= p_task == p_fuel_gauge_task;
            adcs |= p_task == p_adcs_task;
            uhf_radio |= p_task == p_uhf_radio_task;
        }
        if (!fuel_gauge || !adcs || !uhf_radio) {
            test_log("  state %d is missing an always-on task (fuel gauge, ADCS or UHF radio)\n", state);
            missing_always_on++;
        }
    }
    PVDX_ASSERT_MSG(all_have_checkers, "states: every state has a fetch_next_state\n");
    PVDX_ASSERT_MSG(uncontrolled == 0, "states: every listed task is SENSOR or ACTUATOR\n");
    PVDX_ASSERT_MSG(missing_always_on == 0, "states: every state runs fuel gauge, ADCS and UHF radio\n");
    return all_have_checkers;
}

static void test_states_transition_table(void) {
    for (size_t i = 0; i < sizeof(transition_cases) / sizeof(transition_cases[0]); i++) {
        const transition_case_t *const p_case = &transition_cases[i];
        const state_id_t got = mission_states[p_case->from].fetch_next_state(&p_case->in);
        if (got != p_case->expect) {
            test_log("  %s: got state %d, expected %d\n", p_case->name, got, p_case->expect);
        }
        PVDX_ASSERT_MSG(got == p_case->expect, "states: transition case (see above)\n");
    }
}

// The inputs the transitions read, one bit each in a sweep combination. The power override is swept separately
typedef enum {
    SWEEP_SUNLIGHT,
    SWEEP_PHOTO_TAKEN,
    SWEEP_PEROVSKITE_DUE,
    SWEEP_PEROVSKITE_IN_PROGRESS,
    SWEEP_UHF_PASS,
    SWEEP_SBAND_PASS,
    SWEEP_REFLASH_IN_PROGRESS,
    SWEEP_OVERRIDE_PHOTO,
    SWEEP_UTC_VALID,
    SWEEP_REFLASH_DUE,
    SWEEP_BATTERY_LOW,
    NUM_SWEEP_BITS
} sweep_bit_t;

static bool sweep_has(uint32_t bits, sweep_bit_t bit) {
    return (bits >> bit) & 1u;
}

// The state has just been entered (last_transition_tick == current_tick), so no timeout fires. A reflash or sweep that
// isn't due has its last tick equal to that too, so in its own state its start update counts as applied; one that is due
// was last started long ago, so in its own state its start update hasn't arrived yet. The photo override's time is in
// the future, so it is due only when UTC is unknown
static input_t sweep_input(uint32_t bits, power_override_t override) {
    input_t in = {0};
    const TickType_t now = 2u * STATE_S_TO_TICKS(PEROVSKITE_ECLIPSE_INTERVAL_S);
    in.current_tick = now;
    in.last_transition_tick = now;
    in.in_sunlight = sweep_has(bits, SWEEP_SUNLIGHT);
    in.photo_taken_for_downlink = sweep_has(bits, SWEEP_PHOTO_TAKEN);
    // Due in sunlight and in darkness alike
    in.last_perovskite_tick = sweep_has(bits, SWEEP_PEROVSKITE_DUE) ? now - STATE_S_TO_TICKS(PEROVSKITE_ECLIPSE_INTERVAL_S) : now;
    in.perovskite_sweep_in_progress = sweep_has(bits, SWEEP_PEROVSKITE_IN_PROGRESS);
    in.uhf_pass_pending = sweep_has(bits, SWEEP_UHF_PASS);
    in.sband_pass_pending = sweep_has(bits, SWEEP_SBAND_PASS);
    in.reflash_in_progress = sweep_has(bits, SWEEP_REFLASH_IN_PROGRESS);
    in.override_take_photo = sweep_has(bits, SWEEP_OVERRIDE_PHOTO);
    in.override_photo_time = 2000;
    in.utc_valid = sweep_has(bits, SWEEP_UTC_VALID);
    in.current_utc = 1000;
    in.last_reflash_tick = sweep_has(bits, SWEEP_REFLASH_DUE) ? now - pdMS_TO_TICKS(REFLASH_INTERVAL_MS) - 1 : now;
    in.battery_level = sweep_has(bits, SWEEP_BATTERY_LOW) ? 0.0f : 1.0f;
    in.power_state_override = override;
    return in;
}

// The only transitions between two states other than IDLE. Switching pass type goes straight across, since going through
// IDLE would suspend CFDP and drop its transaction; an S-band pass ends straight into low power, since the transmitter
// is the biggest load
static bool spoke_to_spoke_allowed(state_id_t from, state_id_t next) {
    return (from == STATE_UHF_PASS && next == STATE_SBAND_PASS) || (from == STATE_SBAND_PASS && next == STATE_UHF_PASS) ||
        (from == STATE_SBAND_PASS && next == STATE_LOW_POWER_IDLE);
}

// Logs the first violation of a rule only, so that a broken rule does not flood the log
static void sweep_violation(uint32_t *const p_count, const char *const rule, state_id_t from, state_id_t got, uint32_t bits,
                            power_override_t override) {
    if (*p_count == 0) {
        test_log("  %s: from state %d got %d (sweep bits 0x%03lx, override %d)\n", rule, from, got, (unsigned long)bits, override);
    }
    (*p_count)++;
}

static void test_states_sweep(void) {
    uint32_t invalid = 0, bounce = 0, hub = 0, low_power = 0, pass_switch = 0;
    for (uint32_t bits = 0; bits < (1u << NUM_SWEEP_BITS); bits++) {
        // states.h: at most one pass type is pending at a time
        if (sweep_has(bits, SWEEP_UHF_PASS) && sweep_has(bits, SWEEP_SBAND_PASS)) {
            continue;
        }
        for (power_override_t override = AUTO; override < NUM_POWER_OVERRIDES; override++) {
            const input_t in = sweep_input(bits, override);
            // Restated from the power override's definition in states.h rather than taken from states.c
            const bool power_low = override == FORCE_LOW || (override == AUTO && sweep_has(bits, SWEEP_BATTERY_LOW));

            for (state_id_t from = 0; from < NUM_STATES; from++) {
                const state_id_t next = mission_states[from].fetch_next_state(&in);
                if (next >= NUM_STATES) {
                    sweep_violation(&invalid, "next state is valid", from, next, bits, override);
                    continue;
                }
                if (from != STATE_IDLE && next != from && next != STATE_IDLE && !spoke_to_spoke_allowed(from, next)) {
                    sweep_violation(&hub, "every state returns through idle (hub and spoke)", from, next, bits, override);
                }
                // With nothing changed, the next state must not send us straight back: the task manager would switch
                // between the two on every loop, suspending and resuming their tasks each time
                if (next != from) {
                    const state_id_t back = mission_states[next].fetch_next_state(&in);
                    if (back == from) {
                        sweep_violation(&bounce, "no bouncing between two states", from, next, bits, override);
                    }
                }
            }

            const state_id_t from_idle = mission_states[STATE_IDLE].fetch_next_state(&in);
            const state_id_t from_low = mission_states[STATE_LOW_POWER_IDLE].fetch_next_state(&in);
            const state_id_t from_uhf = mission_states[STATE_UHF_PASS].fetch_next_state(&in);
            const state_id_t from_sband = mission_states[STATE_SBAND_PASS].fetch_next_state(&in);
            const state_id_t from_picture = mission_states[STATE_PICTURE_CAPTURE].fetch_next_state(&in);
            const state_id_t from_perovskite = mission_states[STATE_PEROVSKITE_CAPTURE].fetch_next_state(&in);

            if (power_low && from_idle != STATE_LOW_POWER_IDLE) {
                sweep_violation(&low_power, "low power: idle goes to low power", STATE_IDLE, from_idle, bits, override);
            }
            if (power_low && from_sband != STATE_LOW_POWER_IDLE) {
                sweep_violation(&low_power, "low power: sband pass ends", STATE_SBAND_PASS, from_sband, bits, override);
            }
            if (power_low && from_picture != STATE_IDLE) {
                sweep_violation(&low_power, "low power: picture capture goes back to idle", STATE_PICTURE_CAPTURE, from_picture, bits,
                                override);
            }
            if (power_low && from_perovskite != STATE_IDLE) {
                sweep_violation(&low_power, "low power: perovskite capture goes back to idle", STATE_PEROVSKITE_CAPTURE, from_perovskite,
                                bits, override);
            }
            if ((from_low == STATE_LOW_POWER_IDLE) != power_low) {
                sweep_violation(&low_power, "low power: stays exactly while power is low", STATE_LOW_POWER_IDLE, from_low, bits, override);
            }

            if (in.sband_pass_pending && from_uhf != STATE_SBAND_PASS) {
                sweep_violation(&pass_switch, "uhf pass: switches straight to sband", STATE_UHF_PASS, from_uhf, bits, override);
            }
            if (in.uhf_pass_pending && from_uhf != STATE_UHF_PASS) {
                sweep_violation(&pass_switch, "uhf pass: stays while pending", STATE_UHF_PASS, from_uhf, bits, override);
            }
            if (!power_low && in.uhf_pass_pending && from_sband != STATE_UHF_PASS) {
                sweep_violation(&pass_switch, "sband pass: switches straight to uhf", STATE_SBAND_PASS, from_sband, bits, override);
            }
            if (!power_low && in.sband_pass_pending && from_sband != STATE_SBAND_PASS) {
                sweep_violation(&pass_switch, "sband pass: stays while pending", STATE_SBAND_PASS, from_sband, bits, override);
            }
            if ((in.uhf_pass_pending || in.sband_pass_pending) && from_picture != STATE_IDLE) {
                sweep_violation(&pass_switch, "picture: a pass sends it back to idle", STATE_PICTURE_CAPTURE, from_picture, bits, override);
            }
            if ((in.uhf_pass_pending || in.sband_pass_pending) && from_perovskite != STATE_IDLE) {
                sweep_violation(&pass_switch, "perovskite: a pass sends it back to idle", STATE_PEROVSKITE_CAPTURE, from_perovskite, bits,
                                override);
            }
        }
    }
    PVDX_ASSERT_MSG(invalid == 0, "states sweep: every next state is valid\n");
    PVDX_ASSERT_MSG(bounce == 0, "states sweep: no two states send each other back and forth\n");
    PVDX_ASSERT_MSG(hub == 0, "states sweep: every state returns through idle\n");
    PVDX_ASSERT_MSG(low_power == 0, "states sweep: low power rules\n");
    PVDX_ASSERT_MSG(pass_switch == 0, "states sweep: pass rules\n");
}

void test_states_transitions(void) {
    test_log("----- testing state machine transitions -----\n");
    init_states();
    // Calling a NULL fetch_next_state would fault, so stop if the table is broken
    if (!test_states_table()) {
        return;
    }
    test_states_transition_table();
    test_states_sweep();
}
    #endif // TEST_STATES

void test_float(void) {
    test_log("----- testing float -----\n");
    volatile float a = 1.5f;
    volatile float b = 2.25f;
    volatile float c = -4.0f;

    test_log("float arithmetic tests:\n");
    PVDX_ASSERT_MSG(float_close(a + b, 3.75f), "float add\n");
    PVDX_ASSERT_MSG(float_close(a - b, -0.75f), "float sub\n");
    PVDX_ASSERT_MSG(float_close(a * c, -6.0f), "float mul\n");
    PVDX_ASSERT_MSG(float_close(b / a, 1.5f), "float div\n");
    PVDX_ASSERT_MSG(float_close(1.0f / 3.0f * a, 0.5f), "float div then mul\n");
    PVDX_ASSERT_MSG(a < b && c < a, "float compare\n");
    PVDX_ASSERT_MSG((int)(b * c) == -9, "float to int conversion\n");

    test_log("float function call tests:\n");
    PVDX_ASSERT_MSG(float_close(float_mul_add(a, b, c), -0.625f), "float args and return\n");
    PVDX_ASSERT_MSG(float_close(float_scale_sum(3, a, -2, b), 0.0f), "mixed int and float args\n");
    PVDX_ASSERT_MSG(float_close(float_sum18(a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, a, b, c), 22.25f), "float args on stack\n");

    float v[3] = {a, b, c};
    float_vec_scale(v, 3, 2.0f);
    PVDX_ASSERT_MSG(float_close(v[0], 3.0f) && float_close(v[1], 4.5f) && float_close(v[2], -8.0f), "float pointer arg\n");

    test_log("libm float tests:\n");
    PVDX_ASSERT_MSG(float_close(sqrtf(b), a), "sqrtf\n");
    PVDX_ASSERT_MSG(float_close(fabsf(c), 4.0f), "fabsf\n");
    PVDX_ASSERT_MSG(float_close(sinf(0.0f) + cosf(0.0f), 1.0f), "sinf + cosf\n");
    PVDX_ASSERT_MSG(float_close(atan2f(a, a), (float)M_PI / 4.0f), "atan2f\n");
}

// On-board test of the PMB measurement chain: ADG734 pixel routing (via the MCP23017), PVD_CRNT DAC and INA226.
// First a sanity stage checks that every device is present, initializes and responds correctly; only if it
// passes, every pixel is swept from 0 to full scale and the INA226 bus voltage is checked against the commanded
// value. Requires the PMB hardware; results are reported over RTT.

    #define PMB_TEST_STEP_MV 50U                                              // Pixel voltage step
    #define PMB_TEST_TOLERANCE_MV 50                                          // Allowed |measured - commanded| pixel voltage
    #define PMB_TEST_SETTLE_MS 5U                                             // Opamp settling time after a DAC step
    #define PMB_TEST_CONVERSION_TIMEOUT_MS (4U * INA226_CONVERSION_PERIOD_MS) // Two conversions plus margin
    #define PMB_TEST_CHAIN_MIN_SWING_MV (PVD_PIXEL_FULL_SCALE_MV / 2)         // Minimum response to a 0 -> full-scale step

static void test_pmb_sweep_pixel(uint8_t pixel) {
    PVDX_ASSERT_MSG(adg734_select_pixel(pixel) == SUCCESS, "pmb select pixel\n");
    uint8_t selected = PMB_PIXEL_NONE;
    PVDX_ASSERT_MSG(adg734_read_selected(&selected) == SUCCESS && selected == pixel, "pmb pixel select readback\n");

    int out_of_tolerance = 0;
    for (uint32_t target_mv = 0; target_mv <= PVD_PIXEL_FULL_SCALE_MV; target_mv += PMB_TEST_STEP_MV) {
        watchdog_pet();

        ina226_measurement_t m = {0};
        status_t status = pvd_dac_set_pixel_mv(target_mv);
        if (status == SUCCESS) {
            os_delay_ms(PMB_TEST_SETTLE_MS);
            status = ina226_wait_for_fresh_conversion(PMB_TEST_CONVERSION_TIMEOUT_MS);
        }
        if (status == SUCCESS) {
            status = ina226_read_measurement(&m);
        }
        PVDX_ASSERT_MSG(status == SUCCESS, "pmb sweep step comms\n");
        if (status != SUCCESS) {
            test_log("px %2u  set %4u mV  status %d\n", pixel, (unsigned)target_mv, status);
            continue;
        }

        // The opamp regulates FOLLOW, so that is what must match the command; the pixel differs by the shunt drop
        int follow_mv = (int)(m.follow_uv / 1000);
        int pixel_mv = (int)(m.bus_uv / 1000U);
        int error_mv = follow_mv - (int)target_mv;
        test_log("px %2u  set %4u mV  follow %4d mV  err %4d mV  pixel %4d mV  I %8d nA  P %7u nW\n", pixel, (unsigned)target_mv, follow_mv,
                 error_mv, pixel_mv, (int)m.current_na, (unsigned)m.power_nw);

        bool in_tolerance = error_mv <= PMB_TEST_TOLERANCE_MV && error_mv >= -PMB_TEST_TOLERANCE_MV;
        PVDX_ASSERT_MSG(in_tolerance, "pmb opamp output tracks DAC\n");
        if (!in_tolerance) {
            out_of_tolerance++;
        }
    }
    test_log("px %2u  done, %d steps out of tolerance\n", pixel, out_of_tolerance);
}

// Settles, waits for a conversion that reflects the current input, and reads the opamp output voltage (-1 on failure)
static status_t test_pmb_measure_mv(int *measured_mv) {
    os_delay_ms(PMB_TEST_SETTLE_MS);
    status_t status = ina226_wait_for_fresh_conversion(PMB_TEST_CONVERSION_TIMEOUT_MS);
    ina226_measurement_t m = {0};
    if (status == SUCCESS) {
        status = ina226_read_measurement(&m);
    }
    *measured_mv = (status == SUCCESS) ? (int)(m.follow_uv / 1000) : -1;
    return status;
}

// Lists every address that acknowledges on the PMB bus; anything other than the INA226 and MCP23017 is unexpected
static void test_pmb_scan_bus(void) {
    for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
        if (pmb_i2c_probe(addr) == SUCCESS) {
            test_log("pmb: device at 0x%02x%s\n", addr,
                     (addr == INA226_I2C_ADDR)         ? " (INA226)"
                         : (addr == MCP23017_I2C_ADDR) ? " (MCP23017)"
                                                       : " (unexpected)");
        }
    }
}

/**
 * Checks each device and link on its own, in dependency order, so a failure points at one part:
 * I2C bus -> INA226 -> MCP23017 -> ADG734 routing -> DAC -> DAC-to-INA226 measurement chain.
 * Returns the number of failed checks.
 */
static int test_pmb_sanity(void) {
    int failed_before = tests_total - tests_passed;
    test_log("--- pmb sanity checks ---\n");

    // I2C bus and device presence
    test_pmb_scan_bus();

    // BRUTE FORCE I2C ADDRS if needed:
    /*
    test_log(" -------- probing ina226 -------- \n");
    for (uint8_t i = 0; i < UINT8_MAX; ++i) {
        PVDX_ASSERT_MSG(pmb_i2c_probe(i) == SUCCESS, "pmb ina226 acks at: \n");
        test_log("%d\n", i);
    }

    test_log("-------- probing mcp23017 --------\n");
    for (uint8_t i = 0; i < UINT8_MAX; ++i) {
        PVDX_ASSERT_MSG(pmb_i2c_probe(i) == SUCCESS, "pmb mcp23017 acks at: \n");
        test_log("%d\n", i);
    }
    */

    PVDX_ASSERT_MSG(pmb_i2c_probe(INA226_I2C_ADDR) == SUCCESS, "pmb ina226 acks at 0x40\n");
    PVDX_ASSERT_MSG(pmb_i2c_probe(MCP23017_I2C_ADDR) == SUCCESS, "pmb mcp23017 acks at 0x20\n");

    // INA226: identity, init, register readback and a live conversion
    uint16_t value = 0;
    PVDX_ASSERT_MSG(ina226_read_reg(INA226_MANUFACTURER_ID, &value) == SUCCESS && value == INA226_MFG_ID, "pmb ina226 manufacturer id\n");
    PVDX_ASSERT_MSG(ina226_read_reg(INA226_DIE_ID, &value) == SUCCESS && (value & 0xFFF0U) == INA226_DIE_ID_VALUE, "pmb ina226 die id\n");
    PVDX_ASSERT_MSG(ina226_init() == SUCCESS, "pmb ina226 init\n");
    PVDX_ASSERT_MSG(ina226_read_reg(INA226_CONFIG, &value) == SUCCESS && value == INA226_DEFAULT_CONFIG, "pmb ina226 config readback\n");
    PVDX_ASSERT_MSG(ina226_read_reg(INA226_CALIBRATION, &value) == SUCCESS && value == INA226_CAL_VALUE,
                    "pmb ina226 calibration readback\n");
    PVDX_ASSERT_MSG(ina226_wait_for_fresh_conversion(PMB_TEST_CONVERSION_TIMEOUT_MS) == SUCCESS, "pmb ina226 converting\n");

    // ADG734 IN lines float until the MCP23017 drives them, so adg734_init() (which also brings up the MCP23017)
    // runs before anything else touches the expander
    PVDX_ASSERT_MSG(adg734_init() == SUCCESS, "pmb adg734 init\n");

    // MCP23017: a write/readback pattern on DEFVALA/B (inert while GPINTEN = 0) to exercise both directions
    const uint16_t patterns[] = {0xA55AU, 0x5AA5U, 0x0000U};
    for (unsigned i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        uint16_t readback = (uint16_t)~patterns[i];
        PVDX_ASSERT_MSG(mcp23017_write_reg16(MCP23017_DEFVALA, patterns[i]) == SUCCESS &&
                            mcp23017_read_reg16(MCP23017_DEFVALA, &readback) == SUCCESS && readback == patterns[i],
                        "pmb mcp23017 register write/readback\n");
    }

    // ADG734 routing: all IN pins outputs, nothing selected, then each pixel alone. Selection is read from the
    // MCP23017 pin levels, so a stuck or shorted IN line shows up as the wrong pixel or two pixels at once (the
    // switches themselves are only proven by current through the pixel).
    uint16_t iodir = 0xFFFF;
    PVDX_ASSERT_MSG(mcp23017_read_reg16(MCP23017_IODIRA, &iodir) == SUCCESS && iodir == MCP23017_ALL_OUTPUTS,
                    "pmb adg734 IN pins are outputs\n");
    uint8_t selected = 0;
    PVDX_ASSERT_MSG(adg734_read_selected(&selected) == SUCCESS && selected == PMB_PIXEL_NONE, "pmb no pixel selected after init\n");
    for (uint8_t pixel = 0; pixel < PMB_PIXEL_COUNT; pixel++) {
        selected = PMB_PIXEL_NONE;
        bool ok = adg734_select_pixel(pixel) == SUCCESS && adg734_read_selected(&selected) == SUCCESS && selected == pixel;
        if (!ok) {
            test_log("pmb: selecting pixel %u read back %u\n", pixel, selected);
        }
        PVDX_ASSERT_MSG(ok, "pmb adg734 select each pixel\n");
    }
    PVDX_ASSERT_MSG(adg734_deselect_all() == SUCCESS && adg734_read_selected(&selected) == SUCCESS && selected == PMB_PIXEL_NONE,
                    "pmb adg734 deselect all\n");

    // DAC: channel up and accepting writes
    PVDX_ASSERT_MSG(pvd_dac_init() == SUCCESS, "pmb dac init\n");
    PVDX_ASSERT_MSG(pvd_dac_is_ready(), "pmb dac ready\n");

    // Measurement chain: at 0 V the opamp output should sit near 0; a full-scale step on pixel 0 must move it by at
    // least half of full scale (DAC -> divider -> opamp -> shunt -> INA226)
    int zero_mv = -1, full_mv = -1;
    PVDX_ASSERT_MSG(pvd_dac_set_pixel_mv(0) == SUCCESS && test_pmb_measure_mv(&zero_mv) == SUCCESS, "pmb chain read at 0 V\n");
    PVDX_ASSERT_MSG(zero_mv >= 0 && zero_mv <= PMB_TEST_TOLERANCE_MV, "pmb chain idle voltage near 0\n");
    PVDX_ASSERT_MSG(adg734_select_pixel(0) == SUCCESS, "pmb chain select pixel 0\n");
    PVDX_ASSERT_MSG(pvd_dac_set_pixel_mv(PVD_PIXEL_FULL_SCALE_MV) == SUCCESS && test_pmb_measure_mv(&full_mv) == SUCCESS,
                    "pmb chain read at full scale\n");
    PVDX_ASSERT_MSG(full_mv - zero_mv >= (int)PMB_TEST_CHAIN_MIN_SWING_MV, "pmb chain responds to DAC\n");
    test_log("pmb: chain 0 V -> %d mV, full scale -> %d mV\n", zero_mv, full_mv);
    pvd_dac_set_code(0);
    adg734_deselect_all();

    int failures = (tests_total - tests_passed) - failed_before;
    test_log("--- pmb sanity: %d check(s) failed ---\n", failures);
    return failures;
}

// Checks perovskite_flag_pixels() on a made-up sweep (no hardware): one pixel per kind of fault, the rest healthy
static perovskite_sweep_t test_sweep;

void test_perovskite_flags(void) {
    test_log("----- testing perovskite pixel flags -----\n");
    perovskite_sweep_t *s = &test_sweep;
    memset(s, 0, sizeof(*s));
    s->step_count = 8;

    // Healthy pixels: a falling IV curve, offset per pixel so no two match
    for (uint8_t px = 0; px < PEROVSKITE_PIXEL_COUNT; px++) {
        for (uint32_t step = 0; step < PEROVSKITE_STEP_COUNT; step++) {
            s->current[px][step] = step < s->step_count ? (int16_t)(4000 - 400 * (int32_t)step + 50 * px) : PEROVSKITE_SAMPLE_INVALID;
        }
    }
    // px 1: route failed, so nothing measured
    s->pixel_flags[1] = PEROVSKITE_FLAG_ROUTE_FAILED;
    for (uint32_t step = 0; step < s->step_count; step++) {
        s->current[1][step] = PEROVSKITE_SAMPLE_INVALID;
    }
    s->current[2][3] = PEROVSKITE_SAMPLE_INVALID; // px 2: one failed step
    for (uint32_t step = 0; step < s->step_count; step++) {
        s->current[3][step] = (int16_t)((step % 2) ? 2 : -2); // px 3: open, noise around 0
        s->current[4][step] = (int16_t)(1500 + (step % 2));   // px 4: doesn't follow the voltage
        s->current[6][step] = (int16_t)(s->current[5][step] + 1); // px 6: copy of px 5 (stuck mux)
    }
    s->current[7][0] = 32767; // px 7: saturated

    perovskite_flag_pixels(s);

    PVDX_ASSERT_MSG(s->pixel_flags[0] == 0, "perovskite healthy pixel unflagged\n");
    PVDX_ASSERT_MSG(s->pixel_flags[1] == (PEROVSKITE_FLAG_ROUTE_FAILED | PEROVSKITE_FLAG_STEP_FAILED), "perovskite route failed\n");
    PVDX_ASSERT_MSG(s->pixel_flags[2] == PEROVSKITE_FLAG_STEP_FAILED, "perovskite step failed\n");
    PVDX_ASSERT_MSG(s->pixel_flags[3] == PEROVSKITE_FLAG_DEAD, "perovskite dead pixel\n");
    PVDX_ASSERT_MSG(s->pixel_flags[4] == PEROVSKITE_FLAG_FLAT, "perovskite flat pixel\n");
    PVDX_ASSERT_MSG(s->pixel_flags[5] == PEROVSKITE_FLAG_DUPLICATE && s->pixel_flags[6] == PEROVSKITE_FLAG_DUPLICATE,
                    "perovskite duplicate pixels\n");
    PVDX_ASSERT_MSG(s->pixel_flags[7] == PEROVSKITE_FLAG_CLIPPED, "perovskite clipped pixel\n");
    bool rest_clear = true;
    for (uint8_t px = 8; px < PEROVSKITE_PIXEL_COUNT; px++) {
        rest_clear = rest_clear && s->pixel_flags[px] == 0;
    }
    PVDX_ASSERT_MSG(rest_clear, "perovskite other pixels unflagged\n");

    // Flags come from the samples alone: a second run gives the same flags
    s->pixel_flags[0] = PEROVSKITE_FLAG_DEAD;
    perovskite_flag_pixels(s);
    PVDX_ASSERT_MSG(s->pixel_flags[0] == 0 && s->pixel_flags[1] == (PEROVSKITE_FLAG_ROUTE_FAILED | PEROVSKITE_FLAG_STEP_FAILED),
                    "perovskite flags recomputed, route kept\n");
}

void test_pmb(void) {
    test_log("----- testing pmb (on hardware) -----\n");

    if (test_pmb_sanity() != 0) {
        test_log("pmb: sanity checks failed, skipping sweep\n");
        pvd_dac_set_code(0);
        adg734_deselect_all();
        return;
    }

    for (uint8_t pixel = 0; pixel < PMB_PIXEL_COUNT; pixel++) {
        test_pmb_sweep_pixel(pixel);
    }

    // Leave the circuit idle
    PVDX_ASSERT_MSG(pvd_dac_set_code(0) == SUCCESS, "pmb dac to 0\n");
    PVDX_ASSERT_MSG(adg734_deselect_all() == SUCCESS, "pmb deselect all\n");
}

#endif // UNITTEST
