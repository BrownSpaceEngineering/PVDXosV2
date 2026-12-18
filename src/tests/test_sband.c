/**
 * test_sband.c
 *
 * Tests of the S-band path, run on the board like the other tests: the STXG2 driver's argument and state checks, the
 * S-band routing in radio_routing.c, and, if the radio answers, its registers in Config mode.
 *
 * Nothing here puts the STXG2 in Transmit mode, so its PA never turns on and nothing is radiated: the hardware tests
 * stop at Config, and the routing tests never call radio_sband_service() on an S-band pass (that would start
 * transmitting). A board without the radio skips the hardware tests, after waiting out the driver's boot timeout (~5 s).
 *
 * Tests run before the scheduler starts, and before the startup device checks, so the STXG2 isn't marked disabled.
 */

#include "tests/test_sband.h"

#include "ccsds/radio_routing.h"
#include "drivers/stxg2/stxg2.h"
#include "logging.h"
#include "tests/test.h"

#if defined(UNITTEST) && defined(TEST_SBAND)

    // Valid RF settings. The PA power is the flight model's lowest: the flatsat's radio (14-20 dBm) rejects it
    #define T_FREQ_KHZ 2450000u
    #define T_SYM_KSPS 5000u
    #define T_MODCOD 1u
    #define T_POWER_DBM STXG2_POWER_MIN_DBM

static radio_queue_item_t test_item(void) {
    radio_queue_item_t item = {.len = 16, .apid = CCSDS_APID_CFDP};
    for (uint16_t i = 0; i < item.len; i++) {
        item.data[i] = (uint8_t)i;
    }
    return item;
}

// Driver checks that fail before any I2C or SPI, so they need no radio
static void test_sband_driver_args(void) {
    test_log("sband: driver argument and state checks\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_ID, NULL) == ERROR_BAD_ARGS, "read into NULL refused\n");

    PVDX_ASSERT_MSG(stxg2_configure_rf(STXG2_FREQ_MIN_KHZ - 100u, T_SYM_KSPS, T_MODCOD, T_POWER_DBM) == ERROR_BAD_ARGS,
                    "frequency below range refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(STXG2_FREQ_MAX_KHZ + 100u, T_SYM_KSPS, T_MODCOD, T_POWER_DBM) == ERROR_BAD_ARGS,
                    "frequency above range refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ + 50u, T_SYM_KSPS, T_MODCOD, T_POWER_DBM) == ERROR_BAD_ARGS,
                    "frequency off its 100 kHz step refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, STXG2_SYM_RATE_MIN_KSPS - 1000u, T_MODCOD, T_POWER_DBM) == ERROR_BAD_ARGS,
                    "symbol rate below range refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, T_SYM_KSPS + 500u, T_MODCOD, T_POWER_DBM) == ERROR_BAD_ARGS,
                    "symbol rate off its step refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, T_SYM_KSPS, 0, T_POWER_DBM) == ERROR_BAD_ARGS, "MODCOD 0 refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, T_SYM_KSPS, DVBS2_MODCOD_MAX + 1u, T_POWER_DBM) == ERROR_BAD_ARGS,
                    "MODCOD above 28 refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, T_SYM_KSPS, T_MODCOD, STXG2_POWER_MIN_DBM - 1u) == ERROR_BAD_ARGS,
                    "PA power below range refused\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, T_SYM_KSPS, T_MODCOD, STXG2_POWER_MAX_DBM + 1u) == ERROR_BAD_ARGS,
                    "PA power above range refused\n");

    PVDX_ASSERT_MSG(stxg2_route(XBAR_IN_MEMRD + 1u, XBAR_OUT_FRAMER_SHIFT) == ERROR_BAD_ARGS, "unknown crossbar input refused\n");
    PVDX_ASSERT_MSG(stxg2_route(XBAR_IN_SPI, 2) == ERROR_BAD_ARGS, "crossbar output off a nibble refused\n");
    PVDX_ASSERT_MSG(stxg2_route(XBAR_IN_SPI, XBAR_OUT_HS1_SHIFT + 4u) == ERROR_BAD_ARGS, "unknown crossbar output refused\n");
    PVDX_ASSERT_MSG(stxg2_request_retransmit(0, 0) == ERROR_BAD_ARGS, "retransmit of 0 packets refused\n");
    PVDX_ASSERT_MSG(stxg2_request_retransmit(MEM_RT_QUEUE_INDEX_MSK + 1u, 1) == ERROR_BAD_ARGS, "retransmit index above 24 bits refused\n");

    // Nothing started, so nothing to send to or end
    static const uint8_t words[4] = {0x1A, 0xCF, 0xFC, 0x1D};
    PVDX_ASSERT_MSG(stxg2_stream_send(words, sizeof(words)) == ERROR_NOT_READY, "stream send before stream begin refused\n");
    PVDX_ASSERT_MSG(stxg2_stream_end() == SUCCESS, "stream end with no stream is a no-op\n");
    PVDX_ASSERT_MSG(stxg2_store(words, sizeof(words)) == ERROR_NOT_READY, "store before store begin refused\n");
    PVDX_ASSERT_MSG(stxg2_store_end(NULL) == ERROR_NOT_READY, "store end with no store refused\n");
}

// Which radio each stream goes out on, and which packets radio_route_send() turns away. Never brings S-band up
static void test_sband_routing(void) {
    test_log("sband: routing\n");
    radio_queue_item_t item = test_item();

    // No link: everything is on UHF, and nothing can be sent
    radio_link_set_up(false, false);
    radio_sband_service(&(radio_link_view_t){0}); // Nothing up, so nothing to do
    PVDX_ASSERT_MSG(!radio_sband_ready(), "no link: S-band not up\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_IMAGE) == RADIO_UHF, "no link: images on UHF\n");
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, radio_link_view().pass, 0) == -RADIO_ERR_STALE,
                    "no link: send refused as stale\n");

    // UHF pass: everything stays on UHF, and S-band isn't powered
    radio_link_set_up(true, false);
    radio_link_view_t view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && !view.sband, "UHF pass: link up, not S-band\n");
    radio_sband_service(&view);
    PVDX_ASSERT_MSG(!radio_sband_ready() && !radio_sband_take_failure(), "UHF pass: S-band left off\n");
    for (radio_stream_t s = 0; s < RADIO_STREAM_COUNT; s++) {
        PVDX_ASSERT_MSG(radio_route_radio(s) == RADIO_UHF, "UHF pass: every stream on UHF\n");
    }

    // A SYN changing the pass type ends the pass and starts another. CFDP's late packets from the old one are dropped
    const uint32_t uhf_pass = view.pass;
    radio_link_set_up(false, false);
    radio_link_set_up(true, true);
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && view.sband && view.pass == uhf_pass + 1u, "S-band pass: new pass\n");
    item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, uhf_pass, 0) == -RADIO_ERR_STALE,
                    "S-band pass: old pass's packet dropped\n");
    PVDX_ASSERT_MSG(!radio_sband_take_failure(), "S-band pass: a dropped stale packet isn't an S-band failure\n");

    // S-band pass: the CFDP streams go to S-band, the UHF task's own ones stay on UHF
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_PEROVSKITE) == RADIO_SBAND, "S-band pass: perovskite on S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_IMAGE) == RADIO_SBAND, "S-band pass: images on S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_CFDP_REPLY) == RADIO_SBAND, "S-band pass: CFDP replies on S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_UPLINK_CMD) == RADIO_SBAND, "S-band pass: command replies on S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_TELEMETRY) == RADIO_UHF, "S-band pass: telemetry on UHF\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_PUSP) == RADIO_UHF, "S-band pass: PUSP on UHF\n");
    PVDX_ASSERT_MSG(!radio_route_accepts_uplink(RADIO_SBAND, radio_routes[RADIO_STREAM_CFDP_REPLY].vcid), "S-band receives nothing\n");

    // The stream isn't up (radio_sband_service() hasn't run), so a send fails and CFDP is told, once
    item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, view.pass, 0) == -RADIO_ERR_SBAND,
                    "S-band pass: send with the stream down fails\n");
    PVDX_ASSERT_MSG(radio_sband_take_failure(), "S-band pass: failure flagged\n");
    PVDX_ASSERT_MSG(!radio_sband_take_failure(), "S-band pass: failure flag cleared once taken\n");

    // Bad packets are refused before routing
    item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_COUNT, &item, view.pass, 0) == -RADIO_ERR_INVAL, "unknown stream refused\n");
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, NULL, view.pass, 0) == -RADIO_ERR_INVAL, "NULL packet refused\n");
    item.len = 0;
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, view.pass, 0) == -RADIO_ERR_INVAL, "empty packet refused\n");
    item.len = RADIO_PAYLOAD_MAX_SIZE + 1u;
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, view.pass, 0) == -RADIO_ERR_INVAL, "oversized packet refused\n");
    PVDX_ASSERT_MSG(!radio_sband_take_failure(), "refused packets aren't S-band failures\n");

    // Pass end with the stream never up: nothing to power off
    radio_link_set_up(false, false);
    view = radio_link_view();
    radio_sband_service(&view);
    radio_sband_close();
    PVDX_ASSERT_MSG(!radio_sband_ready() && !radio_sband_take_failure(), "pass end: S-band off, no failure\n");
}

// A step that stops whatever it's passed to, counting its calls
static uint32_t step_calls = 0;
static bool step_stop(void) {
    step_calls++;
    return false;
}
static const uint8_t words_for_stopped[4] = {0x1A, 0xCF, 0xFC, 0x1D};

// The real STXG2, if it answers: boot, ID, and its registers in Config mode. Never Transmit, so the PA stays off
static void test_sband_hardware(void) {
    test_log("sband: STXG2 registers (Config mode only, PA stays off)\n");
    const status_t init = stxg2_init();
    if (init != SUCCESS) {
        stxg2_power_off();
        test_log("sband: STXG2 not answering (status %d), skipping its hardware tests\n", init);
        return;
    }

    uint32_t value = 0;
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_ID, &value) == SUCCESS && value == STXG2_ID_VALUE, "hw: ID reads \"STX2\"\n");
    PVDX_ASSERT_MSG(stxg2_set_mode(STXG2_MODE_CONFIG) == SUCCESS, "hw: Config mode\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_MODE, &value) == SUCCESS && (value & MODE_MODE_MSK) == STXG2_MODE_CONFIG, "hw: MODE reads Config\n");

    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ_KHZ, T_SYM_KSPS, T_MODCOD, T_POWER_DBM) == SUCCESS, "hw: RF settings accepted\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_FREQUENCY, &value) == SUCCESS && value == T_FREQ_KHZ, "hw: frequency reads back\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_SYMBOL_RATE, &value) == SUCCESS && value == T_SYM_KSPS, "hw: symbol rate reads back\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_DVBS2_CONF, &value) == SUCCESS && (value & DVBS2_CONF_MODCOD_MSK) == T_MODCOD,
                    "hw: MODCOD reads back\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_PA_CONF_0, &value) == SUCCESS && value == T_POWER_DBM, "hw: PA power reads back\n");

    // The crossbar the S-band stream uses: SPI into the encoder, then disconnected again
    PVDX_ASSERT_MSG(stxg2_route(XBAR_IN_SPI, XBAR_OUT_FRAMER_SHIFT) == SUCCESS, "hw: route SPI to the encoder\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_CROSSBAR, &value) == SUCCESS && ((value >> XBAR_OUT_FRAMER_SHIFT) & 0xFu) == XBAR_IN_SPI,
                    "hw: crossbar reads SPI to the encoder\n");
    PVDX_ASSERT_MSG(stxg2_route(XBAR_IN_NONE, XBAR_OUT_FRAMER_SHIFT) == SUCCESS, "hw: disconnect the encoder\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_CROSSBAR, &value) == SUCCESS && ((value >> XBAR_OUT_FRAMER_SHIFT) & 0xFu) == XBAR_IN_NONE,
                    "hw: crossbar reads the encoder disconnected\n");

    PVDX_ASSERT_MSG(stxg2_get_rf_status(&value) == SUCCESS, "hw: RF status readable\n");
    PVDX_ASSERT_MSG(stxg2_get_board_status(&value) == SUCCESS, "hw: board status readable\n");
    PVDX_ASSERT_MSG(stxg2_check_i2c_status() == SUCCESS, "hw: no I2C errors flagged\n");

    // A stream start the caller stops on its first poll returns at once and never reaches Transmit (what CFDP relies on
    // to park in time). The stop comes before the Transmit mode write, so the PA stays off
    step_calls = 0;
    PVDX_ASSERT_MSG(stxg2_stream_begin(T_FREQ_KHZ, T_SYM_KSPS, T_MODCOD, T_POWER_DBM, step_stop) == ERROR_NOT_READY,
                    "hw: stream start stopped by the caller\n");
    PVDX_ASSERT_MSG(step_calls == 1, "hw: stopped on the first step\n");
    PVDX_ASSERT_MSG(stxg2_read_reg(REG_MODE, &value) == SUCCESS && (value & MODE_MODE_MSK) != STXG2_MODE_TRANSMIT,
                    "hw: stopped stream start never reached Transmit\n");
    PVDX_ASSERT_MSG(stxg2_stream_send(words_for_stopped, sizeof(words_for_stopped)) == ERROR_NOT_READY,
                    "hw: no stream after a stopped start\n");

    stxg2_power_off();
}

void test_sband(void) {
    test_log("----- testing sband -----\n");
    test_sband_driver_args();
    test_sband_routing();
    test_sband_hardware();
}

#endif // UNITTEST && TEST_SBAND
