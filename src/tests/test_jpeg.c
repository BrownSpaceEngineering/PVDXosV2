/**
 * test_jpeg.c
 *
 * Tests of the DHT parsing in jpeg_restart.c, fed a minimal JPEG from a buffer: SOI, a DHT holding one DC table, then
 * an empty SOF2. A table that parses lets the parser reach SOF2, which it reports as unsupported (progressive); a bad
 * one stops it at the DHT with JPEG_RESTART_BAD_INPUT.
 */

#include "tests/test_jpeg.h"

#include <string.h>

#include "drivers/arducam/jpeg_restart.h"
#include "logging.h"
#include "tests/test.h"

#if defined(UNITTEST) && defined(TEST_JPEG)

    #define T_MARKER_PREFIX 0xFF
    #define T_MARKER_SOI 0xD8
    #define T_MARKER_SOF2 0xC2
    #define T_MARKER_DHT 0xC4
    #define T_DHT_CLASS_DC0 0x00  // Table class DC, destination 0
    #define T_DHT_CLASS_BYTES 1   // The byte holding the table class and destination
    #define T_CODE_LENGTHS 16     // A DHT table's code counts, one per code length
    #define T_SEGMENT_LEN_BYTES 2 // A segment's length counts its own two bytes
    #define T_JPEG_BUF_SIZE 512   // SOI, a DHT of up to 255 symbols, and SOF2

typedef struct {
    const uint8_t *data;
    size_t len, pos;
} test_jpeg_input_t;

static size_t test_jpeg_read(void *ctx, uint8_t *buf, size_t cap) {
    test_jpeg_input_t *in = ctx;
    const size_t n = in->len - in->pos < cap ? in->len - in->pos : cap;
    memcpy(buf, &in->data[in->pos], n);
    in->pos += n;
    return n;
}

static bool test_jpeg_discard(void *ctx, const uint8_t *buf, size_t len) {
    return true;
}

// Runs the parser on a JPEG whose DHT has these code counts and symbols 0, 1, 2, ...
static jpeg_restart_result_t test_jpeg_parse_dht(const uint8_t bits[T_CODE_LENGTHS]) {
    static uint8_t jpeg[T_JPEG_BUF_SIZE];
    size_t count = 0;
    for (int i = 0; i < T_CODE_LENGTHS; i++) {
        count += bits[i];
    }
    const size_t seg_len = T_SEGMENT_LEN_BYTES + T_DHT_CLASS_BYTES + T_CODE_LENGTHS + count;

    size_t len = 0;
    jpeg[len++] = T_MARKER_PREFIX;
    jpeg[len++] = T_MARKER_SOI;
    jpeg[len++] = T_MARKER_PREFIX;
    jpeg[len++] = T_MARKER_DHT;
    jpeg[len++] = (uint8_t)(seg_len >> 8);
    jpeg[len++] = (uint8_t)seg_len;
    jpeg[len++] = T_DHT_CLASS_DC0;
    memcpy(&jpeg[len], bits, T_CODE_LENGTHS);
    len += T_CODE_LENGTHS;
    for (size_t i = 0; i < count; i++) {
        jpeg[len++] = (uint8_t)i;
    }
    jpeg[len++] = T_MARKER_PREFIX;
    jpeg[len++] = T_MARKER_SOF2;
    jpeg[len++] = (uint8_t)(T_SEGMENT_LEN_BYTES >> 8);
    jpeg[len++] = (uint8_t)T_SEGMENT_LEN_BYTES;

    test_jpeg_input_t in = {.data = jpeg, .len = len, .pos = 0};
    size_t out_len = 0;
    return jpeg_add_restart_markers(test_jpeg_read, &in, test_jpeg_discard, NULL, &out_len);
}

void test_jpeg(void) {
    test_log("jpeg: DHT code counts\n");

    // T.81 Table K.3, the luminance DC table
    const uint8_t annex_k_dc[T_CODE_LENGTHS] = {0, 1, 5, 1, 1, 1, 1, 1, 1};
    PVDX_ASSERT_MSG(test_jpeg_parse_dht(annex_k_dc) == JPEG_RESTART_UNSUPPORTED, "Annex K DC table parses\n");

    // 255 one-bit codes: the total fits the segment, but only two one-bit codes exist
    const uint8_t too_many[T_CODE_LENGTHS] = {255};
    PVDX_ASSERT_MSG(test_jpeg_parse_dht(too_many) == JPEG_RESTART_BAD_INPUT, "too many codes of one length refused\n");

    // Both one-bit codes used, so no two-bit code is left
    const uint8_t carry[T_CODE_LENGTHS] = {2, 1};
    PVDX_ASSERT_MSG(test_jpeg_parse_dht(carry) == JPEG_RESTART_BAD_INPUT, "code past a full length refused\n");
}

#endif // UNITTEST && TEST_JPEG
