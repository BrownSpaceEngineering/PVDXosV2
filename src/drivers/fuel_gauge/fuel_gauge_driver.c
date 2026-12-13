/**
 * fuel_gauge_driver.c
 *
 * Bare-metal driver for 4x MAX17205 fuel gauges behind a TCA9546A I2C mux.
 * See fuel_gauge_driver.h for the topology and bus/address overview.
 *
 * Access pattern for a gauge: select its mux channel, then talk to the MAX17205.
 * The MAX17205 has two 7-bit I2C addresses depending on the register page:
 *   reg < 0x100 -> 0x36 (ModelGauge m5 page)
 *   reg >= 0x100 -> 0x0B (SBS/NV page; reg byte = reg & 0xFF)
 * 16-bit registers are little-endian (LSB first).
 *
 * The ASF HAL functions (i2c_m_sync_cmd_read/cmd_write/transfer) return 0 on success
 * and a negative value on failure.
 */

#include "fuel_gauge_driver.h"

#include "checks/device_checks.h"
#include "globals.h"
#include "mutexes.h"
#include "os_delay.h"

// Largest downstream payload is a 2-byte register, so no large buffers needed.

// While the gauges are disabled (EPS_ID failed its device check), every pack reads as this placeholder
static void fg_fill_disabled(fg_reading_t *out) {
    out->soc_pct = FG_DISABLED_SOC_PCT;
    out->pack_voltage = FG_DISABLED_PACK_V;
    out->current_a = 0.0f;
    out->temp_c = FG_DISABLED_TEMP_C;
    out->valid = true;
}

// ---------------------- TCA9546A mux ----------------------

static void fg_mux_release_reset(void) {
    // Generated startup drives EPS_RST/PB20 low; the mux cannot ACK until released.
    gpio_set_pin_level(EPS_RST, true);
    gpio_set_pin_function(EPS_RST, GPIO_PIN_FUNCTION_OFF);
    gpio_set_pin_direction(EPS_RST, GPIO_DIRECTION_OUT);
    os_delay_ms(1);
}

// The mux has no internal register: a transaction is just a 1-byte control write (or
// a 1-byte read of the current control byte). Use a raw transfer rather than
// cmd_write, which would prepend a register-address byte.
static int32_t fg_mux_raw_write(uint8_t ctrl) {
    struct _i2c_m_msg msg = {.addr = FG_MUX_ADDR, .flags = I2C_M_STOP, .len = 1, .buffer = &ctrl};
    return i2c_m_sync_transfer(&I2C_SENSORS, &msg);
}

static int32_t fg_mux_raw_read(uint8_t *ctrl) {
    struct _i2c_m_msg msg = {.addr = FG_MUX_ADDR, .flags = I2C_M_STOP | I2C_M_RD, .len = 1, .buffer = ctrl};
    return i2c_m_sync_transfer(&I2C_SENSORS, &msg);
}

/**
 * \brief Opens exactly one mux channel (0-3) and verifies it took.
 * \return SUCCESS, or ERROR_I2C_FAILED / ERROR_SANITY_CHECK_FAILED.
 */
static status_t fg_mux_select(uint8_t channel) {
    if (channel >= FG_NUM_PACKS) {
        return ERROR_BAD_TARGET;
    }

    uint8_t want = FG_MUX_CH(channel);
    if (fg_mux_raw_write(want) != 0) {
        warning("fuel_gauge: mux select write failed (ch=%u)\n", channel);
        return ERROR_I2C_FAILED;
    }

    // Read the control byte back to confirm the channel actually switched.
    uint8_t got = 0xFF;
    if (fg_mux_raw_read(&got) != 0) {
        warning("fuel_gauge: mux control readback failed (ch=%u)\n", channel);
        return ERROR_I2C_FAILED;
    }
    if (got != want) {
        warning("fuel_gauge: mux ch=%u readback 0x%02x != 0x%02x\n", channel, got, want);
        return ERROR_SANITY_CHECK_FAILED;
    }
    return SUCCESS;
}

// Closes all mux channels so the downstream MAX addresses stop shadowing the shared bus.
static void fg_mux_disable(void) {
    if (fg_mux_raw_write(FG_MUX_CH_NONE) != 0) {
        warning("fuel_gauge: mux disable (close all channels) failed\n");
    }
}

// ---------------------- MAX17205 register access ----------------------

// Maps an ASF I2C return code (hal_i2c_m_sync.h) to a short description, so a failed
// transfer says *why* instead of collapsing to a generic error. The key distinction:
// NACK = nobody acknowledged the address (chip silent/absent), vs BUS = an electrical
// fault on the lines. Only used inside warning(), which compiles out in RELEASE builds.
__attribute__((unused)) static const char *fg_i2c_err_str(int32_t rc) {
    switch (rc) {
        case I2C_OK:
            return "OK";
        case I2C_ACK:
            return "ACK";
        case I2C_NACK:
            return "NACK (no device ACKed this address)";
        case I2C_ERR_ARBLOST:
            return "ARBLOST (arbitration lost)";
        case I2C_ERR_BAD_ADDRESS:
            return "BAD_ADDRESS";
        case I2C_ERR_BUS:
            return "BUS ERROR (SDA/SCL electrical fault)";
        case I2C_ERR_BUSY:
            return "BUSY";
        case I2c_ERR_PACKAGE_COLLISION:
            return "PACKAGE_COLLISION";
        default:
            return "unknown";
    }
}

// Reads a 16-bit little-endian register from the currently-selected gauge.
static status_t fg_read_reg16(uint16_t reg, uint16_t *out) {
    uint8_t slave = (reg < 0x100) ? FG_MAX_ADDR_LOW : FG_MAX_ADDR_HIGH;
    uint8_t reg_byte = (uint8_t)(reg & 0xFF);
    uint8_t buf[2] = {0};

    i2c_m_sync_set_slaveaddr(&I2C_SENSORS, slave, I2C_M_SEVEN);
    int32_t rc = i2c_m_sync_cmd_read(&I2C_SENSORS, reg_byte, buf, 2);
    if (rc != 0) {
        warning("fuel_gauge: read reg 0x%03x (slave 0x%02x) failed rc=%ld %s\n", reg, slave, (long)rc, fg_i2c_err_str(rc));
        return ERROR_I2C_FAILED;
    }
    *out = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    return SUCCESS;
}

// ---------------------- Conversions (see datasheet LSBs) ----------------------

static inline float fg_conv_soc(uint16_t raw) {
    return (float)raw / 256.0f; // RepSOC: 1/256 % per LSB
}

static inline float fg_conv_temp(uint16_t raw) {
    return (float)(int16_t)raw / 256.0f; // Temp: 1/256 degC per LSB, signed
}

static inline float fg_conv_batt(uint16_t raw) {
    return (float)raw * 1.25e-3f; // Batt: 1.25 mV per LSB
}

static inline float fg_conv_current(uint16_t raw) {
    // Current: 1.5625 uV across Rsense per LSB, signed.
    return (float)(int16_t)raw * 1.5625e-6f / FG_RSENSE_OHMS;
}

// ---------------------- Public API ----------------------
// Each public function holds i2c_sensors_bus_mutex for its whole mux-select -> read -> close sequence. The *_locked
// helpers expect the caller to hold it.

static status_t fg_read_pack_locked(uint8_t channel, fg_reading_t *out);

// Whether a reading is physically possible (FG_*_MIN / _MAX); logs the first value that isn't. Values are logged as
// integer milli-units, as elsewhere here, to avoid relying on %f.
static bool fg_reading_plausible(uint8_t channel, const fg_reading_t *r) {
    const char *what = NULL;
    float value = 0.0f;
    if (!(r->soc_pct >= FG_SOC_MIN_PCT && r->soc_pct <= FG_SOC_MAX_PCT)) {
        what = "SOC (m%)";
        value = r->soc_pct;
    } else if (!(r->pack_voltage >= FG_PACK_V_MIN && r->pack_voltage <= FG_PACK_V_MAX)) {
        what = "pack voltage (mV)";
        value = r->pack_voltage;
    } else if (!(r->current_a >= -FG_CURRENT_MAX_A && r->current_a <= FG_CURRENT_MAX_A)) {
        what = "current (mA)";
        value = r->current_a;
    } else if (!(r->temp_c >= FG_TEMP_MIN_C && r->temp_c <= FG_TEMP_MAX_C)) {
        what = "temperature (mC)";
        value = r->temp_c;
    }
    if (what != NULL) {
        warning("fuel_gauge: pack %u %s %ld out of range, reading discarded\n", channel, what, (long)(value * 1000.0f));
        return false;
    }
    return true;
}

#if FG_MUX_GAUGE_TEST
static status_t fg_mux_gauge_test_locked(uint8_t channel, fg_reading_t *out, uint16_t *devname, uint16_t *status) {
    if (out == NULL || devname == NULL || status == NULL || channel >= FG_NUM_PACKS) {
        return ERROR_BAD_TARGET;
    }
    memset(out, 0, sizeof(*out));
    *devname = 0;
    *status = 0;

    fg_mux_release_reset();

    status_t result = fg_mux_select(channel);
    if (result == SUCCESS) {
        info("mux-gauge: channel=%u control=0x%02x selected/readback OK\n", channel, FG_MUX_CH(channel));
        result = fg_read_reg16(MAX17205_REG_DEVNAME, devname);
    }
    if (result == SUCCESS) {
        result = fg_read_reg16(MAX17205_REG_STATUS, status);
    }
    if (result == SUCCESS) {
        result = fg_read_pack_locked(channel, out);
    }

    // Isolate the downstream bus even when any of the gauge reads failed.
    int32_t rc = fg_mux_raw_write(FG_MUX_CH_NONE);
    uint8_t control = 0xFF;
    if (rc == 0) {
        rc = fg_mux_raw_read(&control);
    }
    if (rc != 0 || control != FG_MUX_CH_NONE) {
        warning("mux-gauge: all-off cleanup failed rc=%ld read=0x%02x\n", (long)rc, control);
        out->valid = false;
        return rc != 0 ? ERROR_I2C_FAILED : ERROR_SANITY_CHECK_FAILED;
    }
    info("mux-gauge: all channels off/readback OK\n");
    return result;
}

status_t fg_mux_gauge_test(uint8_t channel, fg_reading_t *out, uint16_t *devname, uint16_t *status) {
    lock_mutex(i2c_sensors_bus_mutex);
    status_t result = fg_mux_gauge_test_locked(channel, out, devname, status);
    unlock_mutex(i2c_sensors_bus_mutex);
    return result;
}
#endif

#if FG_MUX_ONLY_TEST
static status_t fg_mux_self_test_locked(void) {
    fg_mux_release_reset();
    info("mux-only: /RESET=PB20 (EPS_RST) driven high\n");
    const uint8_t controls[] = {FG_MUX_CH_NONE, FG_MUX_CH(0), FG_MUX_CH(1), FG_MUX_CH(2), FG_MUX_CH(3)};
    status_t result = SUCCESS;

    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); i++) {
        uint8_t want = controls[i];
        int32_t rc = fg_mux_raw_write(want);
        if (rc != 0) {
            warning("mux-only: addr=0x%02x write=0x%02x failed rc=%ld %s\n", FG_MUX_ADDR, want, (long)rc, fg_i2c_err_str(rc));
            // Read-only discovery distinguishes an unexpected address strap from no response.
            unsigned found = 0;
            for (uint8_t addr = 0x70; addr <= 0x77; addr++) {
                uint8_t control = 0xFF;
                struct _i2c_m_msg msg = {.addr = addr, .flags = I2C_M_STOP | I2C_M_RD, .len = 1, .buffer = &control};
                if (i2c_m_sync_transfer(&I2C_SENSORS, &msg) == 0) {
                    info("mux-only: discovery ACK addr=0x%02x control=0x%02x\n", addr, control);
                    found++;
                }
            }
            info("mux-only: read-only discovery 0x70..0x77: %u responding address(es)\n", found);
            result = ERROR_I2C_FAILED;
            break;
        }

        uint8_t got = 0xFF;
        rc = fg_mux_raw_read(&got);
        if (rc != 0) {
            warning("mux-only: addr=0x%02x read failed rc=%ld %s\n", FG_MUX_ADDR, (long)rc, fg_i2c_err_str(rc));
            result = ERROR_I2C_FAILED;
            break;
        }
        if (got != want) {
            warning("mux-only: write=0x%02x read=0x%02x MISMATCH\n", want, got);
            result = ERROR_SANITY_CHECK_FAILED;
            break;
        }
        info("mux-only: addr=0x%02x write=0x%02x read=0x%02x PASS\n", FG_MUX_ADDR, want, got);
    }

    // Attempt cleanup even after failure; never claim isolation without verifying it.
    int32_t rc = fg_mux_raw_write(FG_MUX_CH_NONE);
    uint8_t got = 0xFF;
    if (rc == 0) {
        rc = fg_mux_raw_read(&got);
    }
    if (rc != 0) {
        warning("mux-only: restore all-off failed rc=%ld %s\n", (long)rc, fg_i2c_err_str(rc));
        return ERROR_I2C_FAILED;
    }
    if (got != FG_MUX_CH_NONE) {
        warning("mux-only: restore all-off read=0x%02x MISMATCH\n", got);
        return ERROR_SANITY_CHECK_FAILED;
    }
    info("mux-only: restore write=0x00 read=0x00 PASS (all channels off)\n");
    return result;
}

status_t fg_mux_self_test(void) {
    lock_mutex(i2c_sensors_bus_mutex);
    status_t result = fg_mux_self_test_locked();
    unlock_mutex(i2c_sensors_bus_mutex);
    return result;
}
#endif

/**
 * \brief Brings up the ALRT input and probes the configured gauges.
 *
 * For each channel this logs Status + the volatile/NV cell-config and capacity
 * registers. The PackCfg/nPackCfg NCELLS field reveals whether the part is set up
 * for a 2S pack, which answers the open "is NV programmed?" question by observation.
 * A failure on one gauge is logged and skipped so a single bad gauge does not block
 * the others. No NV is written in this pass.
 */
status_t init_fuel_gauges(void) {
    if (device_disabled(EPS_ID)) {
        return SUCCESS;
    }
    fg_mux_release_reset();
    lock_mutex(i2c_sensors_bus_mutex);

    // ALRT is a shared active-low open-drain line: input with a pull-up.
    gpio_set_pin_function(EPS_IRQ, GPIO_PIN_FUNCTION_OFF);
    gpio_set_pin_direction(EPS_IRQ, GPIO_DIRECTION_IN);
    gpio_set_pin_pull_mode(EPS_IRQ, GPIO_PULL_UP);

    info("fuel_gauge: TCA9546A mux, %u packs (SERCOM6 SDA=PD09 SCL=PD08)\n", FG_NUM_PACKS);
    status_t result = SUCCESS;
    for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
        if (fg_mux_select(ch) != SUCCESS) {
            warning("fuel_gauge: gauge %u unreachable (channel select failed)\n", ch + 1);
            result = ERROR_I2C_FAILED;
            continue;
        }

        uint16_t devname = 0;
        if (fg_read_reg16(MAX17205_REG_DEVNAME, &devname) != SUCCESS) {
            result = ERROR_I2C_FAILED;
            continue;
        }
        info("fuel_gauge: gauge %u DevName=0x%04x (I2C register read OK)\n", ch + 1, devname);

        uint16_t status = 0, packcfg = 0, npackcfg = 0, designcap = 0, ndesigncap = 0;
        status_t rs = SUCCESS, rp = SUCCESS, rn = SUCCESS, rd = SUCCESS, rnd = SUCCESS;

        rs = fg_read_reg16(MAX17205_REG_STATUS, &status);
        rp = fg_read_reg16(MAX17205_REG_PACKCFG, &packcfg);
        rn = fg_read_reg16(MAX17205_REG_NPACKCFG, &npackcfg);
        rd = fg_read_reg16(MAX17205_REG_DESIGNCAP, &designcap);
        rnd = fg_read_reg16(MAX17205_REG_NDESIGNCAP, &ndesigncap);

        if (rs != SUCCESS || rp != SUCCESS || rn != SUCCESS || rd != SUCCESS || rnd != SUCCESS) {
            warning("fuel_gauge: gauge %u config read error(s)\n", ch + 1);
            result = ERROR_I2C_FAILED;
            continue;
        }

        // NCELLS occupies the low 4 bits of PackCfg/nPackCfg (Fig 37). Log raw + NCELLS.
        info(
            "fuel_gauge: gauge %u: Status=0x%04x PackCfg=0x%04x (NCELLS=%u) "
            "nPackCfg=0x%04x (NCELLS=%u) DesignCap=0x%04x nDesignCap=0x%04x\n",
            ch + 1, status, packcfg, (unsigned)(packcfg & 0x000F), npackcfg, (unsigned)(npackcfg & 0x000F), designcap, ndesigncap);
    }

    fg_mux_disable();
    unlock_mutex(i2c_sensors_bus_mutex);
    return result;
}

static status_t fg_read_pack_locked(uint8_t channel, fg_reading_t *out) {
    if (out == NULL) {
        return ERROR_BAD_TARGET;
    }

    memset(out, 0, sizeof(*out));
    ret_err_status(fg_mux_select(channel), "fuel_gauge: channel select failed in read_pack\n");

    uint16_t soc = 0, batt = 0, current = 0, temp = 0;
    ret_err_status(fg_read_reg16(MAX17205_REG_REPSOC, &soc), "fuel_gauge: RepSOC read failed\n");
    ret_err_status(fg_read_reg16(MAX17205_REG_BATT, &batt), "fuel_gauge: Batt read failed\n");
    ret_err_status(fg_read_reg16(MAX17205_REG_CURRENT, &current), "fuel_gauge: Current read failed\n");
    ret_err_status(fg_read_reg16(MAX17205_REG_TEMP, &temp), "fuel_gauge: Temp read failed\n");

    out->soc_pct = fg_conv_soc(soc);
    out->pack_voltage = fg_conv_batt(batt);
    out->current_a = fg_conv_current(current);
    out->temp_c = fg_conv_temp(temp);
    if (!fg_reading_plausible(channel, out)) {
        return ERROR_SANITY_CHECK_FAILED; // out->valid stays false: left out like a failed read
    }
    out->valid = true;
    return SUCCESS;
}

/**
 * \brief Reads SOC / pack voltage / current / temperature from one gauge.
 * \note Leaves the mux channel open; callers that are done should close it (fg_read_all
 *       does). The caller owns `out`.
 */
status_t fg_read_pack(uint8_t channel, fg_reading_t *out) {
    if (device_disabled(EPS_ID) && out != NULL && channel < FG_NUM_PACKS) {
        fg_fill_disabled(out);
        return SUCCESS;
    }
    lock_mutex(i2c_sensors_bus_mutex);
    status_t result = fg_read_pack_locked(channel, out);
    unlock_mutex(i2c_sensors_bus_mutex);
    return result;
}

/**
 * \brief Reads the configured packs. Failed entries are zeroed and marked invalid.
 *        Closes the mux when done.
 */
status_t fg_read_all(fg_reading_t out[FG_NUM_PACKS]) {
    if (out == NULL) {
        return ERROR_BAD_TARGET;
    }

    if (device_disabled(EPS_ID)) {
        for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
            fg_fill_disabled(&out[ch]);
        }
        return SUCCESS;
    }

    status_t result = SUCCESS;
    lock_mutex(i2c_sensors_bus_mutex);
    for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
        memset(&out[ch], 0, sizeof(out[ch]));
        if (fg_read_pack_locked(ch, &out[ch]) != SUCCESS) {
            warning("fuel_gauge: read of pack %u failed\n", ch + 1);
            result = ERROR_I2C_FAILED;
        }
    }

    fg_mux_disable();
    unlock_mutex(i2c_sensors_bus_mutex);
    return result;
}

/**
 * \brief Selects a channel, reads one 16-bit register, and closes the mux.
 *        Self-contained probe for arbitrary registers (DevName, per-cell voltages, etc.).
 */
status_t fg_read_raw(uint8_t channel, uint16_t reg, uint16_t *out) {
    if (out == NULL) {
        return ERROR_BAD_TARGET;
    }
    if (device_disabled(EPS_ID)) {
        *out = 0;
        return SUCCESS;
    }

    lock_mutex(i2c_sensors_bus_mutex);
    status_t rc = fg_mux_select(channel);
    if (rc == SUCCESS) {
        rc = fg_read_reg16(reg, out);
        fg_mux_disable();
    }
    unlock_mutex(i2c_sensors_bus_mutex);
    return rc;
}

// ---------------------- Bring-up diagnostic ----------------------

void fg_i2c_scan(void) {
    lock_mutex(i2c_sensors_bus_mutex);
    info("fuel_gauge: I2C scan (SERCOM6)...\n");

    uint8_t found = 0;
    // Avoid general-call/reserved addresses and unrelated devices on the shared bus.
    const uint8_t addresses[] = {FG_MAX_ADDR_LOW, FG_MAX_ADDR_HIGH, FG_MUX_ADDR};
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(addresses[0]); i++) {
        uint8_t addr = addresses[i];
        // Presence probe via a WRITE: START, addr+W, one memory-address byte, STOP. The
        // MAX17205 read protocol requires a memory-address write before any read, so a bare
        // read is not a valid transaction for it and can false-negative; a write needs only
        // the address ACK and matches the datasheet write protocol. transfer() returns 0
        // iff the address was ACKed.
        uint8_t reg = 0x00;
        struct _i2c_m_msg msg = {.addr = addr, .flags = I2C_M_STOP, .len = 1, .buffer = &reg};
        if (i2c_m_sync_transfer(&I2C_SENSORS, &msg) == 0) {
            info("fuel_gauge: ACK at 0x%02x\n", addr);
            found++;
        }
    }

    unlock_mutex(i2c_sensors_bus_mutex);
    info("fuel_gauge: scan done (%u device(s) responded)\n", found);
}

// ---------------------- ALRT (polled) ----------------------

// The shared ALRT line is active low: asserted when the pin reads low.
bool fg_alrt_asserted(void) {
    if (device_disabled(EPS_ID)) {
        return false;
    }
    return gpio_get_pin_level(EPS_IRQ) == false;
}

/**
 * \brief When ALRT is asserted, visits each gauge and logs its Status register so the
 *        tripped gauge(s) can be identified. Closes the mux when done.
 */
void fg_scan_alerts(void) {
    if (device_disabled(EPS_ID)) {
        return;
    }
    lock_mutex(i2c_sensors_bus_mutex);
    for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
        if (fg_mux_select(ch) != SUCCESS) {
            continue;
        }
        uint16_t status = 0;
        if (fg_read_reg16(MAX17205_REG_STATUS, &status) != SUCCESS) {
            continue;
        }
        info("fuel_gauge: ALRT scan gauge %u Status=0x%04x\n", ch + 1, status);
    }
    fg_mux_disable();
    unlock_mutex(i2c_sensors_bus_mutex);
}
