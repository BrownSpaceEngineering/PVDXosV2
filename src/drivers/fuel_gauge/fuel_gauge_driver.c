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

// Packs whose last read failed. fg_read_all() warns when a pack starts failing and logs when it reads again; meanwhile
// fg_quiet is set while that pack is read, so a dead gauge doesn't log every register it fails on every 2 s cycle
static bool fg_pack_failing[FG_NUM_PACKS];
static bool fg_quiet = false;

// Whether the mux answered its last select (fg_mux_select). Every gauge sits behind it, so once it stops answering (a
// held or broken bus) the loops over the packs give up on the rest instead of failing on each in turn: each failed
// transfer takes time, and all of it is spent holding i2c_sensors_bus_mutex, which the perovskite task waits on with
// lock_mutex()'s 1 s limit (a fatal when exceeded; soak 20261221T195205Z, PMB bus held)
static bool fg_mux_answering = true;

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
        if (!fg_quiet) {
            warning("fuel_gauge: mux select write failed (ch=%u)\n", channel);
        }
        fg_mux_answering = false;
        return ERROR_I2C_FAILED;
    }

    // Read the control byte back to confirm the channel actually switched.
    uint8_t got = 0xFF;
    if (fg_mux_raw_read(&got) != 0) {
        if (!fg_quiet) {
            warning("fuel_gauge: mux control readback failed (ch=%u)\n", channel);
        }
        fg_mux_answering = false;
        return ERROR_I2C_FAILED;
    }
    fg_mux_answering = true;
    if (got != want) {
        if (!fg_quiet) {
            warning("fuel_gauge: mux ch=%u readback 0x%02x != 0x%02x\n", channel, got, want);
        }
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
        if (!fg_quiet) {
            warning("fuel_gauge: read reg 0x%03x (slave 0x%02x) failed rc=%ld %s\n", reg, slave, (long)rc, fg_i2c_err_str(rc));
        }
        return ERROR_I2C_FAILED;
    }
    *out = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    return SUCCESS;
}

// Writes a 16-bit little-endian register of the currently-selected gauge. The register byte and the word go in one
// transfer: i2c_m_sync_cmd_write() sends the register byte, then the data after a repeated start, which the gauge takes
// as a new write whose first byte (the word's low byte) is the register, so the word was never stored.
static status_t fg_write_reg16(uint16_t reg, uint16_t value) {
    uint8_t slave = (reg < 0x100) ? FG_MAX_ADDR_LOW : FG_MAX_ADDR_HIGH;
    uint8_t buf[3] = {(uint8_t)(reg & 0xFF), (uint8_t)(value & 0xFF), (uint8_t)(value >> 8)};

    struct _i2c_m_msg msg = {.addr = slave, .flags = I2C_M_SEVEN | I2C_M_STOP, .len = sizeof(buf), .buffer = buf};
    int32_t rc = i2c_m_sync_transfer(&I2C_SENSORS, &msg);
    if (rc != 0) {
        warning("fuel_gauge: write reg 0x%03x (slave 0x%02x) failed rc=%ld %s\n", reg, slave, (long)rc, fg_i2c_err_str(rc));
        return ERROR_I2C_FAILED;
    }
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
        if (!fg_quiet) {
            warning("fuel_gauge: pack %u %s %ld out of range, reading discarded\n", channel, what, (long)(value * 1000.0f));
        }
        (void)value; // unused when warning() compiles out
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

// ---------------------- Configuration ----------------------
// A gauge's state of charge is only as good as its configuration (FG_* in fuel_gauge_driver.h). The gauge keeps it in
// shadow RAM, which it recalls from its nonvolatile memory at power-up and applies at every fuel gauge reset. PVDXos
// writes only shadow RAM, never the nonvolatile memory: that takes a Copy NV Block, which the part allows 7 times in
// its life. So after a power-up the gauge is back to whatever its nonvolatile memory holds, and the next boot loads
// the configuration again; a gauge already holding it is left alone, so its learned capacity and charge are kept.

// Register encodings (MAX17205 datasheet): capacity 5 uVh / Rsense per LSB, current 1.5625 uV / Rsense per LSB,
// VEmpty's empty voltage 10 mV per LSB in bits 15:7 and recovery voltage 40 mV per LSB in bits 6:0, nRSense 10 uOhm
#define FG_DESIGNCAP ((uint16_t)(FG_CELL_CAPACITY_MAH * 1e-3f * FG_RSENSE_OHMS / 5.0e-6f + 0.5f))
#define FG_ICHGTERM  ((uint16_t)(FG_CHG_TERM_A * FG_RSENSE_OHMS / 1.5625e-6f + 0.5f))
#define FG_VEMPTY                                                    \
    ((uint16_t)(((uint16_t)(FG_EMPTY_CELL_V / 0.01f + 0.5f) << 7) | \
                ((uint16_t)(FG_RECOVERY_CELL_V / 0.04f + 0.5f) & 0x7Fu)))
#define FG_NRSENSE ((uint16_t)(FG_RSENSE_OHMS / 10e-6f + 0.5f))

// A configuration register: where it lives in shadow RAM, the register a fuel gauge reset restores it to (0 if none),
// and its value
typedef struct {
    uint16_t shadow;
    uint16_t active;
    uint16_t value;
} fg_config_reg_t;

static const fg_config_reg_t fg_config[] = {
    {MAX17205_REG_NPACKCFG, MAX17205_REG_PACKCFG, FG_PACKCFG},
    {MAX17205_REG_NRSENSE, 0, FG_NRSENSE},
    {MAX17205_REG_NDESIGNCAP, MAX17205_REG_DESIGNCAP, FG_DESIGNCAP},
    {MAX17205_REG_NICHGTERM, MAX17205_REG_ICHGTERM, FG_ICHGTERM},
    {MAX17205_REG_NVEMPTY, MAX17205_REG_VEMPTY, FG_VEMPTY},
    {MAX17205_REG_NFULLSOCTHR, MAX17205_REG_FULLSOCTHR, FG_FULLSOCTHR},
};

// Restore-enable bits that must be set; the registers' other bits are left as they are
typedef struct {
    uint16_t reg;
    uint16_t bits;
} fg_config_bits_t;

static const fg_config_bits_t fg_config_bits[] = {
    {MAX17205_REG_NNVCFG0, FG_NNVCFG0_BITS},
    {MAX17205_REG_NNVCFG1, FG_NNVCFG1_BITS},
};

#define FG_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

// Whether the selected gauge holds the configuration, in shadow RAM and in the registers it's restored to. Logs each
// register that differs.
static status_t fg_config_matches_locked(uint8_t gauge, bool *matches) {
    *matches = true;
    for (size_t i = 0; i < FG_ARRAY_LEN(fg_config); i++) {
        const uint16_t regs[2] = {fg_config[i].shadow, fg_config[i].active};
        for (size_t j = 0; j < 2 && regs[j] != 0; j++) {
            uint16_t value = 0;
            ret_err_status(fg_read_reg16(regs[j], &value), "fuel_gauge: configuration read failed\n");
            if (value != fg_config[i].value) {
                info("fuel_gauge: gauge %u reg 0x%03x is 0x%04x, configured 0x%04x\n", gauge, regs[j], value, fg_config[i].value);
                *matches = false;
            }
        }
    }
    for (size_t i = 0; i < FG_ARRAY_LEN(fg_config_bits); i++) {
        uint16_t value = 0;
        ret_err_status(fg_read_reg16(fg_config_bits[i].reg, &value), "fuel_gauge: configuration read failed\n");
        if ((value & fg_config_bits[i].bits) != fg_config_bits[i].bits) {
            info("fuel_gauge: gauge %u reg 0x%03x is 0x%04x, needs bits 0x%04x\n", gauge, fg_config_bits[i].reg, value,
                 fg_config_bits[i].bits);
            *matches = false;
        }
    }
    return SUCCESS;
}

// Writes the configuration to the selected gauge's shadow RAM and restarts its fuel gauge, which applies it. The
// restart drops what the gauge had learned, so this is only for a gauge that doesn't hold the configuration.
static status_t fg_load_config_locked(void) {
    for (size_t i = 0; i < FG_ARRAY_LEN(fg_config); i++) {
        ret_err_status(fg_write_reg16(fg_config[i].shadow, fg_config[i].value), "fuel_gauge: configuration write failed\n");
    }
    for (size_t i = 0; i < FG_ARRAY_LEN(fg_config_bits); i++) {
        uint16_t value = 0;
        ret_err_status(fg_read_reg16(fg_config_bits[i].reg, &value), "fuel_gauge: configuration read failed\n");
        ret_err_status(fg_write_reg16(fg_config_bits[i].reg, value | fg_config_bits[i].bits),
                       "fuel_gauge: configuration write failed\n");
    }
    // The full capacity to start from; the gauge then learns the cells' own and backs it up here
    ret_err_status(fg_write_reg16(MAX17205_REG_NFULLCAPNOM, FG_DESIGNCAP), "fuel_gauge: configuration write failed\n");

    ret_err_status(fg_write_reg16(MAX17205_REG_CONFIG2, MAX17205_CONFIG2_POR_CMD), "fuel_gauge: fuel gauge reset failed\n");
    os_delay_ms(MAX17205_TPOR_MS);
    return SUCCESS;
}

/**
 * \brief Makes sure the selected gauge holds the configuration, loading it if not, and clears Status.POR.
 * \param was_reset set when the gauge was restarted, so its outputs aren't ready until FStat.DNR clears
 * \return SUCCESS; ERROR_SANITY_CHECK_FAILED if the gauge didn't take the configuration; ERROR_I2C_FAILED
 */
static status_t fg_configure_locked(uint8_t channel, bool *was_reset) {
    const uint8_t gauge = channel + 1;
    *was_reset = false;

    // Status.POR says whether the gauge reset since PVDXos last cleared it
    uint16_t status = 0;
    ret_err_status(fg_read_reg16(MAX17205_REG_STATUS, &status), "fuel_gauge: Status read failed\n");

    bool matches = false;
    ret_err_status(fg_config_matches_locked(gauge, &matches), "fuel_gauge: configuration check failed\n");
    if (matches) {
        info("fuel_gauge: gauge %u configured (Status=0x%04x)\n", gauge, status);
    } else {
        info("fuel_gauge: gauge %u loading its configuration (Status=0x%04x)\n", gauge, status);
        ret_err_status(fg_load_config_locked(), "fuel_gauge: configuration load failed\n");
        *was_reset = true;
        ret_err_status(fg_config_matches_locked(gauge, &matches), "fuel_gauge: configuration check failed\n");
        if (matches) {
            info("fuel_gauge: gauge %u configured\n", gauge);
        } else {
            warning("fuel_gauge: gauge %u did not take its configuration; its state of charge may be off\n", gauge);
        }
    }

    // Clear POR (the restart above sets it too), so that the next boot can tell whether the gauge reset in between
    ret_err_status(fg_read_reg16(MAX17205_REG_STATUS, &status), "fuel_gauge: Status read failed\n");
    if (status & MAX17205_STATUS_POR) {
        ret_err_status(fg_write_reg16(MAX17205_REG_STATUS, status & (uint16_t)~MAX17205_STATUS_POR),
                       "fuel_gauge: Status write failed\n");
    }
    return matches ? SUCCESS : ERROR_SANITY_CHECK_FAILED;
}

// After a restart, a gauge's outputs (state of charge among them) aren't computed until FStat.DNR clears, within
// 1.845 s. Waits for the restarted gauges so that the first readings are real ones, releasing the bus in between.
#define FG_DNR_POLL_MS 100

static void fg_wait_data_ready(const bool was_reset[FG_NUM_PACKS]) {
    bool waiting[FG_NUM_PACKS];
    memcpy(waiting, was_reset, sizeof(waiting));

    for (uint32_t waited_ms = 0;; waited_ms += FG_DNR_POLL_MS) {
        bool any_waiting = false;
        lock_mutex(i2c_sensors_bus_mutex);
        for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
            if (!waiting[ch]) {
                continue;
            }
            uint16_t fstat = MAX17205_FSTAT_DNR;
            if (fg_mux_select(ch) == SUCCESS && fg_read_reg16(MAX17205_REG_FSTAT, &fstat) == SUCCESS &&
                !(fstat & MAX17205_FSTAT_DNR)) {
                waiting[ch] = false;
            } else {
                any_waiting = true;
                if (!fg_mux_answering) {
                    break; // The rest wait for the next poll
                }
            }
        }
        fg_mux_disable();
        unlock_mutex(i2c_sensors_bus_mutex);

        if (!any_waiting) {
            return;
        }
        if (waited_ms >= MAX17205_DNR_TIMEOUT_MS) {
            for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
                if (waiting[ch]) {
                    warning("fuel_gauge: gauge %u data still not ready %lu ms after its restart\n", ch + 1, (unsigned long)waited_ms);
                }
            }
            return;
        }
        os_delay_ms(FG_DNR_POLL_MS);
    }
}

/**
 * \brief Brings up the ALRT input and makes sure each gauge is configured (fg_configure_locked).
 *
 * A failure on one gauge is logged and skipped so a single bad gauge does not block the others.
 * \return SUCCESS, or ERROR_I2C_FAILED if a gauge didn't answer. A gauge that didn't take its configuration still
 *         reads, so that is only a warning.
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
    bool was_reset[FG_NUM_PACKS] = {false};
    bool any_reset = false;
    for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
        if (fg_mux_select(ch) != SUCCESS) {
            warning("fuel_gauge: gauge %u unreachable (channel select failed)\n", ch + 1);
            result = ERROR_I2C_FAILED;
            if (!fg_mux_answering) {
                warning("fuel_gauge: mux not answering; gauges %u-%u not tried\n", ch + 2, FG_NUM_PACKS);
                break;
            }
            continue;
        }

        uint16_t devname = 0;
        if (fg_read_reg16(MAX17205_REG_DEVNAME, &devname) != SUCCESS) {
            result = ERROR_I2C_FAILED;
            continue;
        }
        info("fuel_gauge: gauge %u DevName=0x%04x (I2C register read OK)\n", ch + 1, devname);

        if (fg_configure_locked(ch, &was_reset[ch]) == ERROR_I2C_FAILED) {
            result = ERROR_I2C_FAILED;
        }
        any_reset = any_reset || was_reset[ch];
    }

    fg_mux_disable();
    unlock_mutex(i2c_sensors_bus_mutex);

    if (any_reset) {
        fg_wait_data_ready(was_reset);
    }
    return result;
}

static status_t fg_read_pack_locked(uint8_t channel, fg_reading_t *out) {
    if (out == NULL) {
        return ERROR_BAD_TARGET;
    }

    memset(out, 0, sizeof(*out));
    status_t result = fg_mux_select(channel);
    if (result != SUCCESS) {
        if (!fg_quiet) {
            warning("fuel_gauge: channel select failed in read_pack\n");
        }
        return result;
    }

    uint16_t soc = 0, batt = 0, current = 0, temp = 0;
    const struct {
        uint16_t reg;
        uint16_t *value;
        const char *name;
    } regs[] = {
        {MAX17205_REG_REPSOC, &soc, "RepSOC"},
        {MAX17205_REG_BATT, &batt, "Batt"},
        {MAX17205_REG_CURRENT, &current, "Current"},
        {MAX17205_REG_TEMP, &temp, "Temp"},
    };
    for (size_t i = 0; i < FG_ARRAY_LEN(regs); i++) {
        result = fg_read_reg16(regs[i].reg, regs[i].value);
        if (result != SUCCESS) {
            if (!fg_quiet) {
                warning("fuel_gauge: %s read failed\n", regs[i].name);
            }
            return result;
        }
    }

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
        // Once the mux stops answering, the remaining packs fail without being tried (the first is always tried, so a
        // mux that answers again is noticed)
        fg_quiet = fg_pack_failing[ch];
        const bool ok = (ch == 0 || fg_mux_answering) && fg_read_pack_locked(ch, &out[ch]) == SUCCESS;
        fg_quiet = false;
        if (!ok) {
            if (!fg_pack_failing[ch]) {
                warning("fuel_gauge: read of pack %u failed; not logged again until it reads\n", ch + 1);
            }
            result = ERROR_I2C_FAILED;
        } else if (fg_pack_failing[ch]) {
            info("fuel_gauge: pack %u reads again\n", ch + 1);
        }
        fg_pack_failing[ch] = !ok;
    }

    fg_mux_disable();
    unlock_mutex(i2c_sensors_bus_mutex);
    return result;
}

bool fg_mux_reachable(void) {
    return fg_mux_answering;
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
    (void)found; // unused when info() compiles out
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
