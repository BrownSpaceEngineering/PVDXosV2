/**
 * test_sband.c
 *
 * Tests of the S-band path: the STXG2 driver and the S-band stream in radio_routing.c, against a simulated STXG2.
 *
 * Unit test builds link with --wrap for _i2c_m_sync_transfer and spi_m_sync_transfer (src/build_rules.mk), so every I2C
 * and SPI transfer comes through the wrappers below. While the simulation is on, the ones for the S-band radio's buses
 * go to it; everything else (and everything once the tests are done) goes to the real ASF functions. The driver itself
 * is unchanged, and still sets its pins and enables its buses for real.
 *
 * The simulated radio answers register reads and writes the way the driver expects (the "STX2" ID, MODE, framer,
 * crossbar, SPI and RF lock), and records the SPI data it is sent and whether it arrived while it could go out: in
 * Transmit mode, with SPI enabled and routed to the encoder and the framer off. It doesn't model timing, the PA or
 * memory, and can't show that a real STXG2 behaves the same: that needs the radio on the bench.
 *
 * Tests run before the scheduler starts, so the tick count stays put and a failed bring-up is never retried by time.
 */

#include "tests/test_sband.h"

#include <string.h>

#include "ccsds/ccsds.h"
#include "ccsds/radio_routing.h"
#include "ccsds/spp.h"
#include "ccsds/uslp.h"
#include "checks/device_checks.h"
#include "drivers/stxg2/stxg2.h"
#include "hal_i2c_m_sync.h"
#include "hal_spi_m_sync.h"
#include "logging.h"
#include "tests/test.h"

#ifdef UNITTEST

// The real ASF functions, under the names --wrap gives them
int32_t __real__i2c_m_sync_transfer(struct _i2c_m_sync_device *const i2c_dev, struct _i2c_m_msg *msg);
int32_t __real_spi_m_sync_transfer(struct spi_m_sync_descriptor *spi, const struct spi_xfer *xfer);

// The simulated STXG2
static struct {
    bool active;        // S-band transfers go to the simulation
    bool present;       // Answers on I2C. If not, every transfer is NACKed
    uint32_t id;        // REG_ID
    bool rf_locked;     // REG_RF_STATUS reports both synthesizers locked
    uint16_t read_addr; // Address of the read in progress
    bool read_pending;

    uint32_t mode, tf_ctrl, spi_ctrl, xbar, scratch, freq, sym_rate, dvbs2, pa_power, spi_rx_words;

    uint32_t i2c_transfers;    // Every I2C transfer to the radio, answered or not
    uint32_t spi_bytes;        // Every byte sent over SPI
    uint32_t spi_lost_bytes;   // Bytes sent while they couldn't go out (see the top of the file)
    bool rf_set_in_transmit;   // An RF setting was written in Transmit mode, with the PA on
    void (*on_mode)(uint32_t); // Called after each MODE write, with the new mode

    uint8_t cap[256]; // The first bytes sent over SPI since sim_clear_capture()
    size_t cap_len;
} sim;

static void sim_reset(void) {
    memset(&sim, 0, sizeof(sim));
    sim.present = true;
    sim.id = STXG2_ID_VALUE;
    sim.rf_locked = true;
    sim.mode = STXG2_MODE_STANDBY;
}

static void sim_clear_capture(void) {
    sim.cap_len = 0;
}

static bool sim_streaming(void) {
    return sim.mode == STXG2_MODE_TRANSMIT && (sim.spi_ctrl & SPI_CTRL_ENABLE) && !(sim.tf_ctrl & TF_CTRL_ENABLE) &&
        ((sim.xbar >> XBAR_OUT_FRAMER_SHIFT) & 0xFu) == XBAR_IN_SPI;
}

static uint32_t sim_read(uint16_t addr) {
    switch (addr) {
        case REG_ID:
            return sim.id;
        case REG_SCRATCHPAD:
            return sim.scratch;
        case REG_MODE:
            return sim.mode;
        case REG_TF_CTRL:
            return sim.tf_ctrl;
        case REG_SPI_CTRL:
            return sim.spi_ctrl;
        case REG_SPI_STATUS:
            return SPI_STATUS_READY; // Empty: the encoder takes words as fast as they come
        case REG_SPI_RX_CNT:
            return sim.spi_rx_words;
        case REG_CROSSBAR:
            return sim.xbar;
        case REG_RF_STATUS:
            return sim.rf_locked ? RF_STATUS_LOCKED : 0;
        case REG_FREQUENCY:
            return sim.freq;
        case REG_SYMBOL_RATE:
            return sim.sym_rate;
        case REG_DVBS2_CONF:
            return sim.dvbs2;
        case REG_PA_CONF_0:
            return sim.pa_power;
        default:
            return 0; // I2C_STAT and the rest: no flags set
    }
}

static void sim_write(uint16_t addr, uint32_t value) {
    switch (addr) {
        case REG_MODE:
            sim.mode = value & MODE_MODE_MSK;
            if (sim.mode == STXG2_MODE_CONFIG) {
                sim.tf_ctrl |= TF_CTRL_ENABLE; // The radio turns its framer on when it enters Config (USM 9.2.8.1)
            }
            if (sim.on_mode != NULL) {
                sim.on_mode(sim.mode);
            }
            return;
        case REG_TF_CTRL:
            sim.tf_ctrl = value;
            return;
        case REG_SPI_CTRL:
            if ((value & SPI_CTRL_ENABLE) && !(sim.spi_ctrl & SPI_CTRL_ENABLE)) {
                sim.spi_rx_words = 0; // Enabling resets the count (USM 9.2.3.9)
            }
            sim.spi_ctrl = value;
            return;
        case REG_CROSSBAR:
            sim.xbar = value;
            return;
        case REG_SCRATCHPAD:
            sim.scratch = value;
            return;
        case REG_FREQUENCY:
        case REG_SYMBOL_RATE:
        case REG_DVBS2_CONF:
        case REG_PA_CONF_0:
            if (sim.mode == STXG2_MODE_TRANSMIT) {
                sim.rf_set_in_transmit = true;
            }
            if (addr == REG_FREQUENCY) {
                sim.freq = value;
            } else if (addr == REG_SYMBOL_RATE) {
                sim.sym_rate = value;
            } else if (addr == REG_DVBS2_CONF) {
                sim.dvbs2 = value;
            } else {
                sim.pa_power = value;
            }
            return;
        default:
            return;
    }
}

int32_t __wrap__i2c_m_sync_transfer(struct _i2c_m_sync_device *const i2c_dev, struct _i2c_m_msg *msg) {
    if (!sim.active || i2c_dev != &I2C_SBAND.device) {
        return __real__i2c_m_sync_transfer(i2c_dev, msg);
    }
    sim.i2c_transfers++;
    if (!sim.present || msg->addr != STXG2_I2C_ADDR) {
        return I2C_NACK;
    }
    uint8_t *b = msg->buffer;
    if (msg->flags & I2C_M_RD) {
        // The second half of a read: the value, LSB first
        if (!sim.read_pending || msg->len != 4) {
            return I2C_ERR_BUS;
        }
        sim.read_pending = false;
        const uint32_t v = sim_read(sim.read_addr);
        b[0] = (uint8_t)v;
        b[1] = (uint8_t)(v >> 8);
        b[2] = (uint8_t)(v >> 16);
        b[3] = (uint8_t)(v >> 24);
        return I2C_OK;
    }
    if (msg->len == 2) {
        // The first half of a read: the address
        sim.read_addr = (uint16_t)(b[0] | (b[1] << 8));
        sim.read_pending = true;
        return I2C_OK;
    }
    if (msg->len == 6) {
        sim_write((uint16_t)(b[0] | (b[1] << 8)), (uint32_t)b[2] | (uint32_t)b[3] << 8 | (uint32_t)b[4] << 16 | (uint32_t)b[5] << 24);
        return I2C_OK;
    }
    return I2C_ERR_BUS;
}

int32_t __wrap_spi_m_sync_transfer(struct spi_m_sync_descriptor *spi, const struct spi_xfer *xfer) {
    if (!sim.active || spi != &SPI_SBAND) {
        return __real_spi_m_sync_transfer(spi, xfer);
    }
    if (!sim_streaming()) {
        sim.spi_lost_bytes += xfer->size;
    }
    sim.spi_bytes += xfer->size;
    sim.spi_rx_words += xfer->size / 4u;
    for (uint32_t i = 0; i < xfer->size && sim.cap_len < sizeof(sim.cap); i++) {
        sim.cap[sim.cap_len++] = xfer->txbuf[i];
    }
    return (int32_t)xfer->size;
}

#endif // UNITTEST

#if defined(UNITTEST) && defined(TEST_SBAND)

    // Valid RF settings for stxg2_configure_rf()
    #define T_FREQ 2450000u
    #define T_SYM 5000u
    #define T_MODCOD 1u
    #define T_POWER STXG2_POWER_MIN_DBM

static void link_set(bool up, bool sband) {
    radio_link_set_up(up, sband);
}

static void service(void) {
    const radio_link_view_t view = radio_link_view();
    radio_sband_service(&view);
}

static radio_queue_item_t test_item(void) {
    radio_queue_item_t item = {.len = 20, .apid = CCSDS_APID_CFDP};
    for (uint16_t i = 0; i < item.len; i++) {
        item.data[i] = (uint8_t)(0xA0 + i);
    }
    return item;
}

/* ---------- Driver ---------- */

static void test_sband_driver_init(void) {
    test_log("sband: driver init\n");
    sim_reset();
    sim.active = true;
    PVDX_ASSERT_MSG(stxg2_init() == SUCCESS, "init: succeeds with the radio answering\n");
    PVDX_ASSERT_MSG(sim.scratch == 0xB5E0CAFEu, "init: scratchpad written\n");
    stxg2_power_off();

    sim.id = 0x12345678u;
    PVDX_ASSERT_MSG(stxg2_init() == ERROR_SANITY_CHECK_FAILED, "init: wrong ID rejected\n");
    stxg2_power_off();
}

static void test_sband_driver_rf_args(void) {
    test_log("sband: driver RF argument checks\n");
    sim_reset();
    sim.active = true;
    PVDX_ASSERT_MSG(stxg2_init() == SUCCESS, "rf args: init\n");
    const uint32_t before = sim.i2c_transfers;
    PVDX_ASSERT_MSG(stxg2_configure_rf(STXG2_FREQ_MIN_KHZ - 100u, T_SYM, T_MODCOD, T_POWER) == ERROR_BAD_ARGS, "rf args: low frequency\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(STXG2_FREQ_MAX_KHZ + 100u, T_SYM, T_MODCOD, T_POWER) == ERROR_BAD_ARGS, "rf args: high frequency\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ + 50u, T_SYM, T_MODCOD, T_POWER) == ERROR_BAD_ARGS, "rf args: frequency off step\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, STXG2_SYM_RATE_MIN_KSPS - 1000u, T_MODCOD, T_POWER) == ERROR_BAD_ARGS,
                    "rf args: low rate\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, T_SYM + 500u, T_MODCOD, T_POWER) == ERROR_BAD_ARGS, "rf args: rate off step\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, T_SYM, 0, T_POWER) == ERROR_BAD_ARGS, "rf args: MODCOD 0\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, T_SYM, DVBS2_MODCOD_MAX + 1u, T_POWER) == ERROR_BAD_ARGS, "rf args: MODCOD too high\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, T_SYM, T_MODCOD, STXG2_POWER_MIN_DBM - 1u) == ERROR_BAD_ARGS, "rf args: low power\n");
    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, T_SYM, T_MODCOD, STXG2_POWER_MAX_DBM + 1u) == ERROR_BAD_ARGS, "rf args: high power\n");
    PVDX_ASSERT_MSG(sim.i2c_transfers == before, "rf args: nothing written for bad settings\n");

    PVDX_ASSERT_MSG(stxg2_configure_rf(T_FREQ, T_SYM, 4, T_POWER) == SUCCESS, "rf args: good settings accepted\n");
    PVDX_ASSERT_MSG(sim.freq == T_FREQ && sim.sym_rate == T_SYM && (sim.dvbs2 & DVBS2_CONF_MODCOD_MSK) == 4 && sim.pa_power == T_POWER,
                    "rf args: good settings written\n");
    stxg2_power_off();
}

static void test_sband_driver_stream(void) {
    test_log("sband: driver stream\n");
    sim_reset();
    sim.active = true;
    PVDX_ASSERT_MSG(stxg2_init() == SUCCESS, "stream: init\n");

    static const uint8_t words[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    PVDX_ASSERT_MSG(stxg2_stream_send(words, sizeof(words)) == ERROR_NOT_READY, "stream: send before begin refused\n");
    PVDX_ASSERT_MSG(sim.spi_bytes == 0, "stream: nothing sent before begin\n");

    PVDX_ASSERT_MSG(stxg2_stream_begin(T_FREQ, T_SYM, T_MODCOD, T_POWER, NULL) == SUCCESS, "stream: begin\n");
    PVDX_ASSERT_MSG(sim.mode == STXG2_MODE_TRANSMIT, "stream: in Transmit mode\n");
    PVDX_ASSERT_MSG(!(sim.tf_ctrl & TF_CTRL_ENABLE), "stream: framer off\n");
    PVDX_ASSERT_MSG(((sim.xbar >> XBAR_OUT_FRAMER_SHIFT) & 0xFu) == XBAR_IN_SPI, "stream: SPI routed to the encoder\n");
    PVDX_ASSERT_MSG(sim.spi_ctrl & SPI_CTRL_ENABLE, "stream: SPI enabled\n");
    PVDX_ASSERT_MSG(!sim.rf_set_in_transmit, "stream: RF set before the PA came on\n");
    PVDX_ASSERT_MSG(sim.freq == T_FREQ && sim.pa_power == T_POWER, "stream: RF settings written\n");

    PVDX_ASSERT_MSG(stxg2_stream_send(words, 6) == ERROR_BAD_ARGS, "stream: partial word refused\n");
    sim_clear_capture();
    PVDX_ASSERT_MSG(stxg2_stream_send(words, sizeof(words)) == SUCCESS, "stream: send\n");
    PVDX_ASSERT_MSG(sim.spi_bytes == sizeof(words) && sim.cap_len == sizeof(words) && memcmp(sim.cap, words, sizeof(words)) == 0,
                    "stream: bytes reach the radio in order\n");
    PVDX_ASSERT_MSG(sim.spi_lost_bytes == 0, "stream: bytes sent while they could go out\n");

    PVDX_ASSERT_MSG(stxg2_stream_end() == SUCCESS, "stream: end\n");
    PVDX_ASSERT_MSG(sim.mode == STXG2_MODE_CONFIG, "stream: back in Config after end\n");
    PVDX_ASSERT_MSG(!(sim.spi_ctrl & SPI_CTRL_ENABLE), "stream: SPI disabled after end\n");
    PVDX_ASSERT_MSG(((sim.xbar >> XBAR_OUT_FRAMER_SHIFT) & 0xFu) == XBAR_IN_NONE, "stream: encoder disconnected after end\n");

    // Power off ends the stream without a word to the radio
    PVDX_ASSERT_MSG(stxg2_stream_begin(T_FREQ, T_SYM, T_MODCOD, T_POWER, NULL) == SUCCESS, "stream: begin again\n");
    const uint32_t before = sim.i2c_transfers;
    stxg2_power_off();
    PVDX_ASSERT_MSG(sim.i2c_transfers == before, "stream: power off doesn't talk to the radio\n");
    PVDX_ASSERT_MSG(stxg2_stream_send(words, sizeof(words)) == ERROR_NOT_READY, "stream: send after power off refused\n");
}

static void test_sband_driver_no_lock(void) {
    test_log("sband: driver RF not locked (waits ~2 s)\n");
    sim_reset();
    sim.active = true;
    sim.rf_locked = false;
    PVDX_ASSERT_MSG(stxg2_init() == SUCCESS, "no lock: init\n");
    PVDX_ASSERT_MSG(stxg2_stream_begin(T_FREQ, T_SYM, T_MODCOD, T_POWER, NULL) == ERROR_NOT_READY, "no lock: begin fails\n");
    PVDX_ASSERT_MSG(sim.mode != STXG2_MODE_TRANSMIT, "no lock: PA never turned on\n");
    stxg2_power_off();
}

/* ---------- S-band stream (radio_routing.c) ---------- */

// The link goes down as soon as the bring-up puts the radio in Config, as if the pass ended right then
static void end_pass_on_config(uint32_t mode) {
    if (mode == STXG2_MODE_CONFIG) {
        link_set(false, false);
    }
}

static void test_sband_routing_bring_up(void) {
    test_log("sband: routing bring-up and pass end\n");
    sim_reset();
    sim.active = true;

    // A UHF pass leaves S-band alone
    link_set(true, false);
    service();
    PVDX_ASSERT_MSG(sim.i2c_transfers == 0 && !radio_sband_ready(), "bring-up: UHF pass doesn't power S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_IMAGE) == RADIO_UHF, "bring-up: UHF pass routes images to UHF\n");
    link_set(false, false);

    // The startup check failed, which disables the driver (its calls become no-ops): the bring-up must still reach it
    sim.id = 0;
    uncheck_device(SBAND_ID);
    check_device(SBAND_ID);
    PVDX_ASSERT_MSG(device_disabled(SBAND_ID), "bring-up: failed check disables the STXG2\n");
    sim.id = STXG2_ID_VALUE;

    link_set(true, true);
    sim.i2c_transfers = 0;
    service();
    PVDX_ASSERT_MSG(sim.i2c_transfers > 0, "bring-up: talks to a radio whose startup check failed\n");
    PVDX_ASSERT_MSG(radio_sband_ready(), "bring-up: S-band ready\n");
    PVDX_ASSERT_MSG(!radio_sband_take_failure(), "bring-up: no failure\n");
    PVDX_ASSERT_MSG(sim.mode == STXG2_MODE_TRANSMIT && !(sim.tf_ctrl & TF_CTRL_ENABLE), "bring-up: transmitting, framer off\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_IMAGE) == RADIO_SBAND, "bring-up: images go to S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_CFDP_REPLY) == RADIO_SBAND, "bring-up: CFDP replies go to S-band\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_TELEMETRY) == RADIO_UHF, "bring-up: telemetry stays on UHF\n");
    PVDX_ASSERT_MSG(radio_route_radio(RADIO_STREAM_PUSP) == RADIO_UHF, "bring-up: PUSP stays on UHF\n");

    // Servicing the same pass again does nothing
    const uint32_t before = sim.i2c_transfers;
    service();
    PVDX_ASSERT_MSG(sim.i2c_transfers == before && radio_sband_ready(), "bring-up: no second bring-up in a pass\n");

    // Pass end: powered off at once, with no clean stream end over I2C
    const uint32_t pass = radio_link_view().pass;
    link_set(false, false);
    service();
    PVDX_ASSERT_MSG(sim.i2c_transfers == before, "pass end: powered off without talking to the radio\n");
    PVDX_ASSERT_MSG(!radio_sband_ready() && !radio_sband_take_failure(), "pass end: stream down, not a failure\n");
    radio_queue_item_t item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, pass, 0) == -RADIO_ERR_STALE, "pass end: late packet dropped\n");
}

static void test_sband_routing_send(void) {
    test_log("sband: routing send and framing\n");
    sim_reset();
    sim.active = true;
    link_set(true, true);
    service();
    PVDX_ASSERT_MSG(radio_sband_ready(), "send: S-band ready\n");
    const uint32_t pass = radio_link_view().pass;

    radio_queue_item_t item = test_item();
    sim_clear_capture();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, pass, 0) == RADIO_OK, "send: accepted\n");
    PVDX_ASSERT_MSG(sim.spi_lost_bytes == 0, "send: sent while transmitting\n");
    PVDX_ASSERT_MSG(sim.cap_len > 10 && sim.cap_len % 4u == 0, "send: whole words\n");

    // Attached sync marker, then a USLP frame carrying the space packet
    static const uint8_t asm_bytes[4] = {0x1A, 0xCF, 0xFC, 0x1D};
    PVDX_ASSERT_MSG(memcmp(sim.cap, asm_bytes, sizeof(asm_bytes)) == 0, "send: starts with the ASM\n");
    const uint32_t frame_len = (((uint32_t)sim.cap[8] << 8) | sim.cap[9]) + 1u;
    PVDX_ASSERT_MSG(4u + frame_len <= sim.cap_len && sim.cap_len - (4u + frame_len) < 4u, "send: frame filled to a whole word\n");
    bool fill_zero = true;
    for (size_t i = 4u + frame_len; i < sim.cap_len; i++) {
        fill_zero = fill_zero && sim.cap[i] == 0;
    }
    PVDX_ASSERT_MSG(fill_zero, "send: fill is zero\n");

    uslp_transfer_frame_view_t frame;
    const bool frame_err = uslp_transfer_frame_parse(&frame, &sim.cap[4], frame_len);
    PVDX_ASSERT_MSG(!frame_err, "send: USLP frame parses\n");
    if (!frame_err) {
        PVDX_ASSERT_MSG(frame.primary_header.virtual_channel_id == radio_routes[RADIO_STREAM_IMAGE].vcid, "send: image VC\n");
        PVDX_ASSERT_MSG(frame.primary_header.spacecraft_id == CCSDS_SCID, "send: spacecraft ID\n");
        spp_packet_view_t packet;
        const bool packet_err = spp_packet_parse(&packet, frame.datafield, frame.datafield_len);
        PVDX_ASSERT_MSG(!packet_err, "send: space packet parses\n");
        if (!packet_err) {
            PVDX_ASSERT_MSG(packet.header.application_process_id == CCSDS_APID_CFDP, "send: APID\n");
            PVDX_ASSERT_MSG(memcmp(packet.data, item.data, item.len) == 0, "send: data intact\n");
        }
    }

    // A packet from an earlier pass is dropped before it reaches the radio
    const uint32_t bytes = sim.spi_bytes;
    item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, pass - 1u, 0) == -RADIO_ERR_STALE, "send: stale pass refused\n");
    PVDX_ASSERT_MSG(sim.spi_bytes == bytes, "send: stale packet not sent\n");

    // The radio stops answering mid-pass: the send fails, the stream comes down, and CFDP is told
    sim.present = false;
    item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, pass, 0) == -RADIO_ERR_SBAND, "send: failed write reported\n");
    PVDX_ASSERT_MSG(!radio_sband_ready(), "send: stream down after a failed write\n");
    PVDX_ASSERT_MSG(radio_sband_take_failure() && !radio_sband_take_failure(), "send: failure flagged once\n");
    item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, pass, 0) == -RADIO_ERR_SBAND, "send: refused while down\n");
    (void)radio_sband_take_failure();

    // No retry until RADIO_SBAND_RETRY_MS has passed (the tick count doesn't move before the scheduler)
    sim.present = true;
    const uint32_t transfers = sim.i2c_transfers;
    service();
    PVDX_ASSERT_MSG(sim.i2c_transfers == transfers && !radio_sband_ready(), "send: no retry before the retry time\n");

    link_set(false, false);
    service();
}

static void test_sband_routing_failures(void) {
    test_log("sband: routing bring-up failures\n");
    sim_reset();
    sim.active = true;

    // A send with the stream not up yet (CFDP got there first) fails
    link_set(true, true);
    radio_queue_item_t item = test_item();
    PVDX_ASSERT_MSG(radio_route_send(RADIO_STREAM_IMAGE, &item, radio_link_view().pass, 0) == -RADIO_ERR_SBAND,
                    "fail: send before bring-up\n");
    PVDX_ASSERT_MSG(radio_sband_take_failure(), "fail: send before bring-up flagged\n");

    // Wrong ID: the bring-up fails and is flagged
    sim.id = 0;
    service();
    PVDX_ASSERT_MSG(!radio_sband_ready() && radio_sband_take_failure(), "fail: bad bring-up flagged\n");
    PVDX_ASSERT_MSG(sim.mode != STXG2_MODE_TRANSMIT, "fail: PA never on\n");
    link_set(false, false);
    service();

    // The pass ends during the bring-up: stopped, powered off, and not a failure
    sim_reset();
    sim.active = true;
    sim.on_mode = end_pass_on_config;
    link_set(true, true);
    service();
    sim.on_mode = NULL;
    PVDX_ASSERT_MSG(!radio_sband_ready(), "abort: stream not up\n");
    PVDX_ASSERT_MSG(!radio_sband_take_failure(), "abort: not counted as a failure\n");
    PVDX_ASSERT_MSG(sim.mode != STXG2_MODE_TRANSMIT, "abort: PA never on\n");

    // The next S-band pass brings it up again
    link_set(true, true);
    service();
    PVDX_ASSERT_MSG(radio_sband_ready(), "abort: next pass brings it up\n");
    link_set(false, false);
    service();
}

void test_sband(void) {
    test_log("----- testing sband -----\n");
    test_sband_driver_init();
    test_sband_driver_rf_args();
    test_sband_driver_stream();
    test_sband_driver_no_lock();
    test_sband_routing_bring_up();
    test_sband_routing_send();
    test_sband_routing_failures();

    // Leave everything as the startup checks expect it: link down, radio off, the real buses, and the STXG2 unchecked
    link_set(false, false);
    radio_sband_close();
    sim.active = false;
    uncheck_device(SBAND_ID);
}

#endif // UNITTEST && TEST_SBAND
