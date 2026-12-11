/**
 * src/checks/device_checks.c
 *
 * header file for checking the state of hardware device for PVDX
 *
 * Created: 20251102 SUN
 * Authors: Zach Mahan
 */

#include "checks/device_checks.h"

#include <stddef.h>
#include <stdint.h>

#include "arducam_driver.h"
#include "drivers/at86rf215/at86rf215.h"
#include "drivers/at86rf215/regs.h"
#include "drivers/fuel_gauge/fuel_gauge_driver.h"
#include "drivers/gyro/gyro_driver.h"
#include "drivers/mram/mram_map.h"
#include "drivers/pmb/ina226.h"
#include "drivers/pmb/mcp23017.h"
#include "drivers/pmb/pmb_i2c.h"
#include "drivers/stxg2/stxg2.h"
#include "drivers/thermistor/thermistor_driver.h"
#include "globals.h"
#include "logging.h"
#include "magnetometer_driver.h"
#include "os_delay.h"
#include "photodiode_driver.h"
#include "telemetry/telemetry.h"
#include "watchdog_driver.h"

// forward declarations of check functions
bool check_magnetometer(void);
bool check_photodiodes(void);
bool check_gyro(void);
bool check_mram(void);
bool check_camera(void);
bool check_sband(void);
bool check_uhf(void);
bool check_perovskite(void);
bool check_fuel_gauges(void);
bool check_thermistors(void);
// ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

// ~~~ for safety, these structures should be local to this source file ~~~
typedef struct device_check_state {
    bool checked;
    bool valid;
    bool checking;              // the check function is running, so its own driver calls get through the gate
    bool ever_checked;          // a result exists, so a later change of it gets logged
    TickType_t last_check_tick; // when the check function last ran
    bool ground_disabled;       // disabled by the ground (device_set_ground_override()), whatever the check says
} device_check_state_t;

static device_check_state_t device_states[NUM_DEVICES] = {0}; // inits every field to false/0 for each entry

// The ground overrides changed since device_ground_overrides_save() last saved them (or that save failed)
static bool ground_overrides_unsaved = false;

// Saved in MRAM_REGION_DEVICES: bit n set if device n is ground-disabled. A record whose size changes is rejected, so
// this stays a uint32_t (room for 32 devices) as devices are added
#define DEVICE_OVERRIDES_RECORD_OFFSET 0x000u
typedef uint32_t device_overrides_record_t;
_Static_assert(NUM_DEVICES <= 32, "device_overrides_record_t must have a bit for each device");

static bool (*device_check_functions[NUM_DEVICES])(void) = {
    //    func ptr      |  device_id_t
    // -------------------------------
    &check_magnetometer, // MAGNETOMETER_ID
    &check_photodiodes,  // PHOTODIODE_ID
    &check_gyro,         // GYROSCOPE_ID
    &check_mram,         // MRAM_ID
    NULL,                // MAGNETORQUERS_ID
    &check_sband,        // SBAND_ID
    &check_uhf,          // UHF_ID
    &check_fuel_gauges,  // EPS_ID — the four battery fuel gauges
    NULL,                // DISPLAY_ID — write-only over SPI, so nothing to check; the display task inits it
    &check_camera,       // CAMERA_ID
    &check_perovskite,   // PEROVSKITE_ID
    &check_thermistors,  // THERMISTOR_ID
};

// ^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

bool check_all_devices_on_startup(void) {
    bool at_least_one_failed = false;

    info("CHECKING ALL DEVICES...\n");
    info("1 = OKAY / 0 = NOT OKAY...\n");
    for (device_id_t device_id = 0; device_id < NUM_DEVICES; device_id++) {
        // These run before the scheduler, with the hardware watchdog (~16 s) still running from the bootloader and
        // no watchdog task to feed it. With devices missing/failing, each check waits out its timeouts (S-band alone takes
        // over 5 s), and together they outlast it. Feeding it before each check still resets the board if any one
        // check hangs.
        watchdog_feed(WDT);
        bool device_okay = check_device(device_id);
        at_least_one_failed = at_least_one_failed || !device_okay;
        info("%-20s: %d\n", device_name_of(device_id), device_okay);
    }

    return at_least_one_failed;
}

bool check_device(device_id_t device_id) {
    // guard against invalid device_id given
    if (device_id >= NUM_DEVICES) {
        warning("Invalid device_id_t passed to `check_devices`\n");
        return false;
    }
    // guard against calling a null fn
    if (device_check_functions[device_id] == NULL) {
        warning("Check function for device_id %s is NULL\n", device_name_of(device_id));
        return false;
    }
    device_check_state_t *const state = &device_states[device_id];
    // A ground-disabled device isn't touched at all, and its last result is kept for when the ground enables it again
    if (state->ground_disabled) {
        return false;
    }
    // only run the check function if "checked" is false for a device
    if (!state->checked) {
        const bool was_valid = state->valid;
        state->checking = true;
        const bool valid = device_check_functions[device_id]();
        state->checking = false;
        state->valid = valid;
        state->checked = true;
        state->last_check_tick = xTaskGetTickCount();
        if (device_id == UHF_ID) {
            telemetry_update_uhf_data(valid ? TEL_DEVICE_STATUS_OK : TEL_DEVICE_STATUS_BROKEN);
        }

        // Only log a change, so a device that stays dead doesn't log on every re-check
        if (!valid && (was_valid || !state->ever_checked)) {
            warning("%s disabled: its driver calls are now no-ops\n", device_name_of(device_id));
        } else if (valid && state->ever_checked && !was_valid) {
            info("%s re-enabled\n", device_name_of(device_id));
        }
        state->ever_checked = true;
    }
    return state->valid;
}

bool device_disabled(device_id_t device_id) {
    if (device_id >= NUM_DEVICES) {
        return false;
    }
    const device_check_state_t *const state = &device_states[device_id];
    return state->ground_disabled || (state->checked && !state->valid && !state->checking);
}

void device_recheck_if_due(device_id_t device_id) {
    if (!device_disabled(device_id) || device_states[device_id].ground_disabled) {
        return;
    }
    if (xTaskGetTickCount() - device_states[device_id].last_check_tick < pdMS_TO_TICKS(DEVICE_RECHECK_INTERVAL_MS)) {
        return;
    }
    uncheck_device(device_id);
    check_device(device_id);
}

bool device_report_failure(device_id_t device_id) {
    if (device_id >= NUM_DEVICES || device_check_functions[device_id] == NULL) {
        return false;
    }
    const device_check_state_t *const state = &device_states[device_id];
    // A disabled device is re-checked by device_recheck_if_due() (a ground-disabled one never is)
    if (state->checking || device_disabled(device_id)) {
        return device_disabled(device_id);
    }
    if (state->checked && xTaskGetTickCount() - state->last_check_tick < pdMS_TO_TICKS(DEVICE_FAILURE_RECHECK_MS)) {
        return false;
    }
    debug("%s failed in use, checking it again\n", device_name_of(device_id));
    uncheck_device(device_id);
    return !check_device(device_id);
}

bool device_has_check(device_id_t device_id) {
    return device_id < NUM_DEVICES && device_check_functions[device_id] != NULL;
}

bool device_set_ground_override(device_id_t device_id, bool enabled) {
    if (!device_has_check(device_id)) {
        return false;
    }
    device_check_state_t *const state = &device_states[device_id];
    if (state->ground_disabled == !enabled) {
        info("%s already ground-%s\n", device_name_of(device_id), enabled ? "enabled" : "disabled");
        return true;
    }

    // TODO(flagged): the ground can disable UHF_ID, the only uplink radio. Nothing can then reach the satellite to enable
    // it again, so it stays off until something else reboots the board (the override is RAM only). Revisit whether UHF
    // should be refused, or come back on by itself after a timeout
    if (!enabled) {
        // TODO(flagged): heaters forced off on a ground disable of the thermistors. Without readings nothing controls
        // them, and with the thermistor task suspended a heater left on would stay on. Revisit whether the ground should
        // be able to leave them in some other state. After the flag, so a control step that runs later reads the
        // disabled placeholder (warmer than HEATER_OFF_C) and leaves them off
        state->ground_disabled = true;
        ground_overrides_unsaved = true;
        if (device_id == THERMISTOR_ID) {
            heaters_off();
        }
        info("%s disabled by the ground: its driver calls are now no-ops\n", device_name_of(device_id));
        return true;
    }

    taskENTER_CRITICAL();
    state->ground_disabled = false;
    ground_overrides_unsaved = true;
    // A device whose last check failed is re-checked by its owning task on its next device_recheck_if_due(), instead of
    // DEVICE_RECHECK_INTERVAL_MS after that check. Its check isn't run here: it must run in the task that owns the device
    if (state->checked && !state->valid) {
        state->last_check_tick = xTaskGetTickCount() - pdMS_TO_TICKS(DEVICE_RECHECK_INTERVAL_MS);
    }
    const bool recheck_due = state->checked && !state->valid;
    taskEXIT_CRITICAL();
    info("%s enabled by the ground%s\n", device_name_of(device_id), recheck_due ? ", re-checked by its task before use" : "");
    return true;
}

bool device_ground_disabled(device_id_t device_id) {
    return device_id < NUM_DEVICES && device_states[device_id].ground_disabled;
}

bool device_ground_overrides_save(void) {
    if (!ground_overrides_unsaved) {
        return true;
    }
#ifdef NO_MRAM
    ground_overrides_unsaved = false;
    return true;
#else
    device_overrides_record_t record = 0;
    for (device_id_t device_id = 0; device_id < NUM_DEVICES; device_id++) {
        if (device_states[device_id].ground_disabled) {
            record |= (device_overrides_record_t)1u << device_id;
        }
    }
    if (!mram_record_save(MRAM_REGION_DEVICES, DEVICE_OVERRIDES_RECORD_OFFSET, &record, sizeof(record))) {
        warning("device overrides: MRAM save failed, will retry\n");
        return false;
    }
    ground_overrides_unsaved = false;
    info("device overrides: saved 0x%08lx\n", (unsigned long)record);
    return true;
#endif
}

void device_ground_overrides_restore(void) {
#ifdef NO_MRAM
    info("device overrides: NO_MRAM build, none restored\n");
#else
    device_overrides_record_t record = 0;
    if (!mram_record_load(MRAM_REGION_DEVICES, DEVICE_OVERRIDES_RECORD_OFFSET, &record, sizeof(record))) {
        info("device overrides: none saved, every device enabled\n");
        return;
    }
    for (device_id_t device_id = 0; device_id < NUM_DEVICES; device_id++) {
        // A device that has lost its check since the save can't be disabled any more (device_set_ground_override())
        const bool disabled = (record & ((device_overrides_record_t)1u << device_id)) != 0u && device_has_check(device_id);
        device_states[device_id].ground_disabled = disabled;
        if (disabled) {
            // Its driver was never initialised this boot, so the device (heaters included) is still in its reset state
            warning("%s disabled by the ground before this boot: its driver calls are no-ops\n", device_name_of(device_id));
        }
    }
#endif
}

void uncheck_device(device_id_t device_id) {
    device_states[device_id].checked = false;
}

bool check_and_uncheck_device(device_id_t device_id) {
    bool original_checked = device_states[device_id].checked;
    device_states[device_id].checked = false;
    return original_checked;
}

const char *device_name_of(device_id_t device_id) {
    static const char *names[NUM_DEVICES] = {
        "MAGNETOMETER_ID", "PHOTODIODE_ID", "GYROSCOPE_ID", "MRAM_ID",   "MAGNETORQUERS_ID", "SBAND_ID",
        "UHF_ID",          "EPS_ID",        "DISPLAY_ID",   "CAMERA_ID", "PEROVSKITE_ID",    "THERMISTOR_ID",
    };
    return names[device_id];
}

// ------------------- check function definitions ----------------------
// - these should wrap device drivers/hardware interaction functions

// RM3100 built-in self test (RM3100 user manual 5.6.1): STE set, the longest timeout (BW = 4 sleep cycles) and the most
// LR periods (BP = 4)
#define RM3100_BIST_START 0x8Fu
// Wait before the test, for the measurement init_rm3100() starts to finish, and for the test itself. The manual's
// example waits 10 ms instead of polling DRDY
#define RM3100_BIST_WAIT_MS 10u

/**
 * Runs the RM3100's built-in self test, which checks its three LR oscillators, and leaves STE clear so the next POLL
 * write takes a measurement again. Only the result is reported: a failed axis doesn't fail the check
 *
 * \return the BIST register while STE is still set (bits 4-6 are XOK/YOK/ZOK; 0xFF is a pass), or 0 if it couldn't run
 */
static uint8_t run_magnetometer_bist(void) {
    uint8_t start = RM3100_BIST_START;
    uint8_t poll = RM3100_SINGLE; // a write to POLL starts the test while STE is set
    uint8_t stop = 0;
    uint8_t bist = 0;

    os_delay_ms(RM3100_BIST_WAIT_MS);
    if (rm3100_write_reg(NULL, RM3100_BIST_REG, &start, 1) == SUCCESS && rm3100_write_reg(NULL, RM3100_POLL_REG, &poll, 1) == SUCCESS) {
        os_delay_ms(RM3100_BIST_WAIT_MS);
        // Only valid while STE is set, so read before clearing it
        if (rm3100_read_reg(NULL, RM3100_BIST_REG, &bist, 1) != SUCCESS) {
            bist = 0;
        }
    }
    if (rm3100_write_reg(NULL, RM3100_BIST_REG, &stop, 1) != SUCCESS) {
        warning("magnetometer: could not clear STE after the self test\n");
    }
    return bist;
}

// init_rm3100() only succeeds if REVID read back as RM3100_REVID_VALUE, so that's the REVID on success. 0 on failure.
// The self test only runs on a magnetometer that answered
bool check_magnetometer(void) {
    const bool okay = init_rm3100() == SUCCESS;
    telemetry_update_magnetometer_registers(okay ? RM3100_REVID_VALUE : 0, okay ? run_magnetometer_bist() : 0);
    return okay;
}

bool check_gyro(void) {
    return init_gyro_hardware() == SUCCESS;
}

// Passes only if main.c's mram_map_init() found all three MRAM chips OK (every write goes to all three).
// A NO_MRAM build never initializes MRAM, so it fails.
bool check_mram(void) {
#ifdef NO_MRAM
    info("MRAM: compiled out (NO_MRAM build)\n");
    return false;
#else
    mram_status_t status = mram_map_status();
    telemetry_update_mram_status(status);
    bool all_okay = true;
    for (uint8_t mram = 1; mram <= 3; mram++) {
        uint8_t state = get_mram_state(status, mram);
        info("MRAM%u state: %u (1 = OK)\n", mram, state);
        all_okay = all_okay && (state == MRAM_STATE_OK);
    }
    return all_okay;
#endif
}

bool check_camera(void) {
    bool okay = init_arducam_hardware(ARDUCAM_DEFAULT_RESOLUTION) == SUCCESS;
#if defined(BURN_SEQUENCE) && defined(BURN_SEQUENCE_CAMERA_CHECK_CAPTURE)
    // main.c configures RTT channel 2 before the device checks in the burn sequence
    okay = okay && capture_rtt() == SUCCESS;
#endif
    // Nothing uses the camera again until a capture, which wakes it
    arducam_sleep();
    return okay;
}

// S-band (STXG2): stxg2_init() powers the radio, waits for boot, checks the "STX2" ID and does a
// scratchpad write/readback (from s-band-driver)
bool check_sband(void) {
    bool okay = stxg2_init() == SUCCESS;
    stxg2_power_off();
    return okay;
}

// UHF (AT86RF215): reset + init, part-number check, then write/readback/restore of both RFn_CS
// registers to exercise the write path (from at86-tx-rx-test's test_at86)
static struct at86rf215 uhf_check_dev;

static bool check_uhf_cs_write(const char *name, uint16_t reg) {
    uint8_t original = 0, readback = 0;
    if (at86rf215_reg_read_8(&uhf_check_dev, &original, reg) != AT86RF215_OK) {
        warning("uhf check: %s_CS read failed\n", name);
        return false;
    }
    const uint8_t expected = (uint8_t)~original;
    bool okay = at86rf215_reg_write_8(&uhf_check_dev, expected, reg) == AT86RF215_OK &&
        at86rf215_reg_read_8(&uhf_check_dev, &readback, reg) == AT86RF215_OK && readback == expected;
    if (!okay) {
        warning("uhf check: %s_CS wrote 0x%02x, read back 0x%02x\n", name, expected, readback);
    }
    // Always restore the original channel spacing
    okay = (at86rf215_reg_write_8(&uhf_check_dev, original, reg) == AT86RF215_OK) && okay;
    return okay;
}

bool check_uhf(void) {
    spi_m_sync_enable(&SPI_UHF);

    uhf_check_dev.clko_os = AT86RF215_RF_CLKO_OFF;
    uhf_check_dev.clk_drv = AT86RF215_RF_DRVCLKO2;
    uhf_check_dev.rf_femode_09 = AT86RF215_RF_FEMODE0;
    uhf_check_dev.rf_femode_24 = AT86RF215_RF_FEMODE0;
    uhf_check_dev.xo_fs = 0;
    uhf_check_dev.xo_trim = 0;
    uhf_check_dev.irqmm = 0;
    uhf_check_dev.irqp = 0;
    uhf_check_dev.pad_drv = AT86RF215_RF_DRV2;

    int ret = at86rf215_init(&uhf_check_dev);
    if (ret != AT86RF215_OK) {
        warning("uhf check: at86rf215_init failed (%d)\n", ret);
        return false;
    }
    ret = at86rf215_conn_check(&uhf_check_dev);
    info("uhf check: family 0x%02x version 0x%02x (conn_check %d)\n", uhf_check_dev.priv.family, uhf_check_dev.priv.version, ret);
    if (ret != AT86RF215_OK) {
        return false;
    }
    return check_uhf_cs_write("RF09", REG_RF09_CS) && check_uhf_cs_write("RF24", REG_RF24_CS);
}

// Perovskite measurement board: I2C bus, INA226 + MCP23017 present, INA226 manufacturer/die ID.
// Read-only identity checks from pmb-driver-mock's test_pmb sanity checks (no DAC/ADG734 actuation).
bool check_perovskite(void) {
    if (pmb_i2c_probe(INA226_I2C_ADDR) != SUCCESS) {
        warning("perovskite check: INA226 did not ACK at 0x%02x\n", INA226_I2C_ADDR);
        return false;
    }
    if (pmb_i2c_probe(MCP23017_I2C_ADDR) != SUCCESS) {
        warning("perovskite check: MCP23017 did not ACK at 0x%02x\n", MCP23017_I2C_ADDR);
        return false;
    }
    uint16_t mfg = 0, die = 0;
    if (ina226_read_reg(INA226_MANUFACTURER_ID, &mfg) != SUCCESS || mfg != INA226_MFG_ID ||
        ina226_read_reg(INA226_DIE_ID, &die) != SUCCESS || (die & 0xFFF0U) != INA226_DIE_ID_VALUE) {
        warning("perovskite check: INA226 ID mfg=0x%04x die=0x%04x\n", mfg, die);
        return false;
    }
    return true;
}

// Fuel gauges (EPS): runs the driver init, which releases the mux reset, then selects each of the four
// mux channels and reads that gauge's DevName and config, warning for each gauge that doesn't answer. Passes while
// at least one gauge answers: the fuel gauge task already skips a pack that doesn't read, so only losing all four
// disables the gauges. Read-only (no NV writes), so the fuel gauge task can run it again later.
bool check_fuel_gauges(void) {
    if (init_fuel_gauges() == SUCCESS) {
        return true;
    }
    for (uint8_t ch = 0; ch < FG_NUM_PACKS; ch++) {
        uint16_t devname = 0;
        if (fg_read_raw(ch, MAX17205_REG_DEVNAME, &devname) == SUCCESS) {
            return true;
        }
    }
    return false;
}

// Photodiodes: reads all 18 channels and logs each code. Fails if any ADC read fails, or if every channel reads the
// same value above the light floor (e.g. all pinned at full scale), which a working array never does. A fully dark
// array only warns, since startup can happen in eclipse, where every channel legitimately reads near zero.
#define PHD_CHECK_LIGHT_FLOOR 50 // ADC code a lit channel should exceed

bool check_photodiodes(void) {
    if (init_photodiodes() != SUCCESS) {
        warning("photodiode check: init failed\n");
        return false;
    }

    uint16_t codes[PHD_COUNT];
    if (phd_read_all(codes) != SUCCESS) {
        warning("photodiode check: ADC read failed\n");
        return false;
    }

    uint16_t lo = 0xFFFF, hi = 0;
    uint8_t lit = 0;
    for (uint8_t i = 0; i < PHD_COUNT; i++) {
        info("photodiode check: PHD_%u code %u\n", i, codes[i]);
        if (codes[i] > PHD_CHECK_LIGHT_FLOOR) {
            lit++;
        }
        if (codes[i] < lo) {
            lo = codes[i];
        }
        if (codes[i] > hi) {
            hi = codes[i];
        }
    }
    info("photodiode check: %u/%u channels above %u, range %u..%u\n", lit, PHD_COUNT, PHD_CHECK_LIGHT_FLOOR, lo, hi);

    if (lit == 0) {
        warning("photodiode check: no channel above the light floor (dark/eclipse, or array disconnected)\n");
        return true;
    }
    if (hi == lo) {
        warning("photodiode check: all channels read %u (array not responding?)\n", lo);
        return false;
    }
    return true;
}

// Thermistors + heaters: runs the driver init (ADC1 setup, both heater enables driven off), then reads each
// thermistor and warns unless it gives a non-railed ADC code (a railed code means an open or shorted divider) and a
// plausible temperature. Passes while at least one thermistor reads: heater_control_update() already stands a pair
// partner or the consensus in for a broken one, so only losing all four disables the thermistors. The heaters are
// left off: they have no feedback the MCU can read, and switching them on is actuation, so the check only confirms
// their enables were driven off.
#define THERM_CHECK_MIN_C -40.0f
#define THERM_CHECK_MAX_C 85.0f

bool check_thermistors(void) {
    if (init_thermistors() != SUCCESS) {
        warning("thermistor check: init failed\n");
        return false;
    }

    bool all_okay = true;
    uint8_t readable = 0;
    for (uint8_t i = 0; i < THERM_COUNT; i++) {
        uint16_t code = 0;
        if (therm_read_raw(i, &code) != SUCCESS) {
            warning("thermistor check: T%u ADC read failed\n", i);
            continue;
        }
        if (code == 0 || (float)code / THERM_ADC_FS >= THERM_K_OPEN) {
            warning("thermistor check: T%u code %u railed (open or shorted divider)\n", i, code);
            continue;
        }
        float temp_c = 0.0f;
        if (therm_read_celsius(i, &temp_c) != SUCCESS || temp_c < THERM_CHECK_MIN_C || temp_c > THERM_CHECK_MAX_C) {
            warning("thermistor check: T%u code %u -> %ld mC out of range\n", i, code, (long)(temp_c * 1000.0f));
            continue;
        }
        info("thermistor check: T%u code %u -> %ld mC\n", i, code, (long)(temp_c * 1000.0f));
        readable++;
    }
    if (readable == 0) {
        warning("thermistor check: no thermistor reads\n");
        all_okay = false;
    }

    for (uint8_t h = 0; h < THERM_HEATER_COUNT; h++) {
        if (heater_is_on(h)) {
            warning("thermistor check: heater %u not off after init\n", h + 1);
            all_okay = false;
        }
    }
    return all_okay;
}
