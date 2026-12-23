/**
 * adcs_task.c
 *
 * Sensor, timing and actuator glue between PVDXos and the adcs-c `body()` step
 *
 * Created: September 20, 2025
 * Modified: November 13, 2026
 * Authors: Avinash Patel, Yi Lyo, Alexander Thaep, Zach Mahan, Siddharta Laloux
 */

#include "tasks/adcs/adcs_task.h"

#include <math.h>
#include <string.h>

#include "checks/device_checks.h"
#include "drivers/gyro/gyro_driver.h"
#include "drivers/magnetometer/magnetometer_driver.h"
#include "drivers/magnetorquer/magnetorquer_driver.h"
#include "drivers/photodiode/photodiode_driver.h"
#include "globals.h"
#include "libraries/adcs/include/body.h"
#include "libraries/adcs/include/photodiode_determination.h"
#include "libraries/adcs/include/quat.h"
#include "libraries/cmd_dispatcher/cmd_dispatcher.h"
#include "logging.h"
#include "os_delay.h"
#include "state_machine.h"
#include "task_list.h"
#include "tasks/adcs/adcs_persist.h"
#include "tasks/fuel_gauge/fuel_gauge_task.h"
#include "tasks/uhf_radio/uhf_radio_task.h"
#include "telemetry/telemetry.h"
#include "utc.h"

#define DEG_TO_RAD (3.14159265358979f / 180.0f)
#define MICROTESLA_TO_TESLA 1e-6f
#define TESLA_TO_NANOTESLA 1e9f
#define SECONDS_PER_DAY 86400.0
#define UNIX_EPOCH_JD 2440587.5

// How often UTC is saved to MRAM. A reboot loses up to this much time, plus however long the reboot takes.
#define ADCS_UTC_SAVE_PERIOD_S 60u
// After a save fails, how long to wait before trying again. MRAM refuses every write in STATE_LOW_POWER_IDLE, so this
// keeps the first save after it ends from waiting a whole period. It isn't every step because a chip marked failed
// makes every mram_record_save() report failure, and that shouldn't turn into an MRAM write every 100 ms.
#define ADCS_UTC_SAVE_RETRY_S 10u
// A saved TLE older than this is not restored, since SGP4's error grows by around a km per day
#define ADCS_TLE_MAX_RESTORE_AGE_DAYS 14.0
// The photodiodes have to agree on sunlight or eclipse for this many steps in a row (about 1 s) before it is reported,
// so that noise near the terminator doesn't flip the state machine's input back and forth
#define ADCS_SUNLIGHT_DEBOUNCE_STEPS 10
// How often the sensor readings are logged (debug), in steps (about 5 s): for the flatsat test rig, without filling the log
#define ADCS_SENSOR_LOG_STEPS 50

// The RM3100 takes about 7 ms to measure all three axes at a cycle count of 200 (see its user manual), so this will
// usually be enough on the first check
#define ADCS_MAG_CONVERSION_MS 8
#define ADCS_MAG_MAX_EXTRA_CHECKS 10

// The SCH16T sets its frames' status bits while the UHF PA transmits (on the flat sat nearly every flagged frame fell
// in a beacon burst or a transmit turn). Such a read is a bad sample, not a failed gyro, so it is only reported (which
// re-checks the gyro, resetting it) once no good reading has come for longer than this
#define ADCS_GYRO_FLAGGED_GRACE_MS (2 * UHF_BEACON_BURST_MS)
// Flagged readings come in short streaks through every transmission, so after the first warning of a boot they're only
// counted, and the count is logged this often (if there were any)
#define ADCS_GYRO_FLAGGED_REPORT_MS 60000u

// TODO(blocked on hardware team): confirm these are V/R (the current at 100% duty); lower safety limits would get exceeded
static const float MTQ_FULL_DUTY_CURRENT_A[3] = {0.156f, 0.156f, 0.104f};
// MTQ_FULL_DUTY_CURRENT_A holds at this coil temperature. Above it, the copper coils' resistance rises by
// MTQ_COIL_TEMP_COEFF_PER_C of its value per degree, so a full duty drives less current.
// TODO(blocked on hardware team): the temperature MTQ_FULL_DUTY_CURRENT_A was measured at
#define MTQ_REFERENCE_TEMP_C      21.0f
#define MTQ_COIL_TEMP_COEFF_PER_C 0.00393f

// The same values as the uplinked and downlinked tel_adcs_opmode_t. body() runs every step in both; the mode is
// passed to it with body_set_detumble_only(), and body() does all of the control (B-dot, hand-off, pointing).
typedef enum {
    ADCS_MODE_DO_POINT = TEL_ADCS_OPMODE_POINT,              // B-dot until body() hands off to pointing
    ADCS_MODE_DETUMBLE_ONLY = TEL_ADCS_OPMODE_DETUMBLE_ONLY, // B-dot only; body() never hands off
} adcs_mode_t;

// All of this is only touched by the ADCS task itself: commands reach it through its queue
static adcs_mode_t adcs_mode = ADCS_MODE_DO_POINT;

static bool sensor_fault = false; // whether a sensor failed its device check during the current step

static bool in_sunlight = false; // debounced; starts out matching the task manager's default
static uint8_t sunlight_disagree_steps = 0;

static uint32_t last_utc_save_time = 0;    // UTC of the last save that succeeded (or of the one restored at boot)
static uint32_t last_utc_save_attempt = 0; // UTC of the last save tried, whether or not it worked; paces retries

// Whether the clock has been set from the ground (or by an explicit set-UTC command) since this boot. RAM only, so it
// is false after every reboot: the UTC restored from MRAM is behind by however long the satellite was off, so it is
// kept for the TLE age check but body() isn't told the time is valid (B-dot only) until the ground sends the time.
//
// DESIGN CONSEQUENCE: after ANY reboot (watchdog, brown-out, reflash, commanded) the ADCS cannot point until the next
// ground packet reaches us, even with a good TLE restored from MRAM. body() keeps detumbling (B-dot) and all of its
// checks run, but with time_valid false it has no orbit, so no field model, sun vector, or hand-off to pointing
// (orbit_fail_reason reads BODY_ORBIT_TIME_INVALID). That was chosen over trusting the restored clock, which is behind
// by the whole time the satellite was off: a wrong time puts the field model and sun vector in the wrong place, and
// the filter would converge to a wrong attitude without knowing it. The ground can see which case it is in from the
// TEL_ADCS_FLAG_TIME_FROM_GROUND bit in the beacon.
static bool time_from_ground = false;
// Whether a clock set by the ground has made it into MRAM this boot. Until it has, every ground time tries to save
// (see set_ground_time()), so a first ground time that arrives while MRAM refuses writes is still saved later.
static bool ground_time_saved = false;

static adcs_tle_t pending_tle; // a TLE waiting for body() to look at it; only valid if tle_pending is set
static bool tle_pending = false;

// A ground-set sensor map / coil configuration (SET_ADCS_CONFIG) that MRAM hasn't taken yet; retried every
// ADCS_UTC_SAVE_RETRY_S by adcs_save_state(), so a config sent while MRAM refuses writes still survives a later reboot
static bool config_save_pending = false;
static TickType_t config_save_attempt_ticks = 0;

// A timed ground override (ADCS_OVERRIDE): B-dot only, or magnetorquers off. RAM only, so a reboot ends it. Timed by
// the OS tick count (wraps safely: only the difference from the start is used), not UTC, so a clock change can't
// extend it.
static uint8_t override_kind = UPLINK_ADCS_OVERRIDE_CANCEL;
static TickType_t override_start_ticks = 0;
static TickType_t override_length_ticks = 0;

// Copied out by adcs_get_telemetry(), which runs on other tasks
static tel_adcs_data_t telemetry_snapshot;

/* ---------- ORBIT AND TIME ---------- */

status_t adcs_get_time(int *const unix_time, int *const jd_scalar, float *const jd_frac) {
#ifdef PLANT_SIM
    // body() has to see the plant's simulated time, which advances by a fixed step per tick rather than in real time
    return adcs_mock_get_time(unix_time, jd_scalar, jd_frac);
#endif

    uint32_t utc;
    const status_t result = utc_get(&utc);
    if (result != SUCCESS) {
        return result;
    }

    *unix_time = (int)utc;
    utc_to_jd(utc, jd_scalar, jd_frac);
    return SUCCESS;
}

static status_t offer_tle(const adcs_tle_t *const tle) {
    if (!body_set_tle_metadata(tle->bstar, tle->epoch_jd)) {
        warning("adcs: rejected a TLE with an invalid B* or epoch\n");
        return ERROR_BAD_ARGS;
    }

    pending_tle = *tle;
    tle_pending = true;
    return SUCCESS;
}

void adcs_tle_from_uplink(const uplink_adcs_parameters_t *const params, adcs_tle_t *const tle) {
    // body() takes the mean elements in a different order from TLE line 2, and in radians
    tle->mean[0] = params->mean_motion;
    tle->mean[1] = params->eccentricity;
    tle->mean[2] = params->inclination * DEG_TO_RAD;
    tle->mean[3] = params->raan * DEG_TO_RAD;
    tle->mean[4] = params->argument_of_perigee * DEG_TO_RAD;
    tle->mean[5] = params->mean_anomaly * DEG_TO_RAD;
    tle->bstar = params->bstar;
    tle->epoch_jd = params->epoch_jd;
}

const float *adcs_get_tle_update(void) {
    return tle_pending ? pending_tle.mean : NULL;
}

// Stops offering the pending TLE once body() has looked at it. body() counts every TLE it accepts or rejects, so a
// change in either counter across the body() call means it saw this one; if neither changed (no trusted time yet, or it
// returned early on a bad gyro sample while pointing) the TLE stays pending for the next step. A rejected TLE has used
// up its metadata in body(), so it is dropped rather than retried: the ground resends the whole TLE (tle_last_reject
// says why, see the BODY_ORBIT_* codes in body.h).
static void resolve_pending_tle(const body_sensor_rejects_t *const before, const body_sensor_rejects_t *const after) {
    if (!tle_pending) {
        return;
    }

    if (after->tle_accepted != before->tle_accepted) {
        info("adcs: TLE accepted\n");
        adcs_persist_save_tle(&pending_tle);
        tle_pending = false;
    } else if (after->tle_rejected != before->tle_rejected) {
        warning("adcs: body() rejected the TLE (reason %u), dropped it\n", after->tle_last_reject);
        tle_pending = false;
    }
}

/* ---------- GROUND CONFIGURATION ---------- */

// body()'s coil configuration as TEL_ADCS_COIL_* bits (what the beacon sends, and what SET_ADCS_CONFIG takes)
static uint8_t coil_config_bits(void) {
    float sign[3];
    bool enabled[3];
    body_get_coil_config(sign, enabled);
    uint8_t bits = 0;
    for (size_t i = 0; i < 3; i++) {
        if (enabled[i]) {
            bits |= (uint8_t)(TEL_ADCS_COIL_ENABLED_X << i);
        }
        if (sign[i] < 0.0f) {
            bits |= (uint8_t)(TEL_ADCS_COIL_REVERSED_X << i);
        }
    }
    return bits;
}

static void set_coil_config_bits(const uint8_t bits) {
    float sign[3];
    bool enabled[3];
    for (size_t i = 0; i < 3; i++) {
        enabled[i] = (bits & (TEL_ADCS_COIL_ENABLED_X << i)) != 0u;
        sign[i] = (bits & (TEL_ADCS_COIL_REVERSED_X << i)) != 0u ? -1.0f : 1.0f;
    }
    body_set_coil_config(sign, enabled);
}

static void save_config(void) {
    adcs_config_t config;
    body_get_sensor_maps(config.mag_map, config.gyro_map);
    config.coil_config = coil_config_bits();
    config_save_attempt_ticks = xTaskGetTickCount();
    config_save_pending = !adcs_persist_save_config(&config);
    if (config_save_pending) {
        warning("adcs: ground config not saved yet, will retry\n");
    }
}

// body_reset() goes back to the as-built maps and coils, so a ground-set configuration is applied again after it
static void restore_config(void) {
    adcs_config_t config;
    if (!adcs_persist_load_config(&config)) {
        return; // none saved: as built
    }
    if (!body_set_sensor_maps(config.mag_map, config.gyro_map)) {
        // Can't happen for a config this code saved (it only saves maps body() accepted); keep the as-built maps
        warning("adcs: saved sensor maps are invalid, using the as-built ones\n");
    }
    set_coil_config_bits(config.coil_config & UPLINK_ADCS_COIL_CONFIG_MASK);
    info("adcs: restored ground config (coils 0x%x)\n", (unsigned)config.coil_config);
}

void adcs_restore_state(void) {
    // First, and whatever happens to the clock and TLE below: the sensor maps and coils are needed even for B-dot
    restore_config();

    // UTC has to come first, or the TLE would be propagated to the wrong time
    uint32_t saved_utc;
    if (!adcs_persist_load_utc(&saved_utc) || utc_set(saved_utc) != SUCCESS) {
        info("adcs: no saved UTC to restore\n");
        return;
    }
    last_utc_save_time = saved_utc;
    info("adcs: restored UTC %lu\n", (unsigned long)saved_utc);

    adcs_tle_t saved_tle;
    if (!adcs_persist_load_tle(&saved_tle)) {
        info("adcs: no saved TLE to restore\n");
        return;
    }

    int jd_scalar;
    float jd_frac;
    utc_to_jd(saved_utc, &jd_scalar, &jd_frac);
    const double tle_age_days = fabs((double)jd_scalar + (double)jd_frac - saved_tle.epoch_jd);
    if (!(tle_age_days <= ADCS_TLE_MAX_RESTORE_AGE_DAYS)) {
        warning("adcs: saved TLE is too old to restore\n");
        return;
    }

    // body() has no separate restore path: a restored TLE is checked exactly like an uplinked one
    if (offer_tle(&saved_tle) == SUCCESS) {
        info("adcs: restored saved TLE\n");
    }
}

// How far apart two times are, either way round (the ground can set the clock backwards)
static uint32_t seconds_between(const uint32_t a, const uint32_t b) {
    return a > b ? a - b : b - a;
}

// Saves UTC to MRAM. last_utc_save_time only moves when the save really happened: MRAM refuses writes in
// STATE_LOW_POWER_IDLE, and counting a refused save as done would leave the old time in MRAM for another full period
static void save_utc(const uint32_t utc) {
    last_utc_save_attempt = utc;
    if (!adcs_persist_save_utc(utc)) {
        debug("adcs: UTC save failed, will retry\n");
        return;
    }
    last_utc_save_time = utc;
    if (time_from_ground) {
        ground_time_saved = true;
    }
}

void adcs_save_state(void) {
    uint32_t utc;
    if (utc_get(&utc) == SUCCESS && seconds_between(utc, last_utc_save_time) >= ADCS_UTC_SAVE_PERIOD_S &&
        seconds_between(utc, last_utc_save_attempt) >= ADCS_UTC_SAVE_RETRY_S) {
        save_utc(utc);
    }
    if (config_save_pending &&
        (TickType_t)(xTaskGetTickCount() - config_save_attempt_ticks) >= ADCS_UTC_SAVE_RETRY_S * configTICK_RATE_HZ) {
        save_config();
    }
}

/* ---------- COMMANDS ---------- */

// Sets the clock from a trusted source (ground time) and saves it, so a reboot can restore it as an estimate
static status_t set_ground_time(const uint32_t unix_time) {
    uint32_t previous;
    const bool had_clock = utc_get(&previous) == SUCCESS;
    const status_t result = utc_set(unix_time);
    if (result != SUCCESS) {
        warning("adcs: rejected UTC %lu\n", (unsigned long)unix_time);
        return result;
    }
    if (!time_from_ground) {
        info("adcs: time set from the ground (%lu)\n", (unsigned long)unix_time);
    }
    // Set before saving, so that save_utc() counts this save as the ground time being saved
    time_from_ground = true;

    // Every ground station packet carries the time, so most calls only nudge the clock by a second or so and are not
    // saved here: adcs_save_state() saves the running clock every ADCS_UTC_SAVE_PERIOD_S anyway. It is saved right away
    // only when that matters:
    //   - a real correction: the clock was unreadable or off by at least a save period (e.g. the first packet after a
    //     reboot, when the restored clock is behind by the time the satellite was off). Waiting up to a period would
    //     risk losing the correction to a reboot.
    //   - the first ground time of this boot has not reached MRAM yet (it was refused in STATE_LOW_POWER_IDLE, or a
    //     chip write failed); retried at most every ADCS_UTC_SAVE_RETRY_S, like adcs_save_state()
    const bool correction = !had_clock || seconds_between(unix_time, previous) >= ADCS_UTC_SAVE_PERIOD_S;
    const bool retry_due = !ground_time_saved && seconds_between(unix_time, last_utc_save_attempt) >= ADCS_UTC_SAVE_RETRY_S;
    if (correction || retry_due) {
        save_utc(unix_time);
    }
    return SUCCESS;
}

// The data of a CMD_DATA_ADCS_UPLINK command (a copy of the uplinked bytes), or NULL if it isn't one
static const uint8_t *uplink_data(const command_t *const p_cmd) {
    if (p_cmd->data_type != CMD_DATA_ADCS_UPLINK) {
        return NULL;
    }
    return p_cmd->data.adcs_uplink;
}

// The last uplinked TLE not yet run, from adcs_uplink_tle() (the CFDP task). A TLE doesn't fit in a command, and the
// uplink buffer is reused once the uplink is dispatched, so it waits here. A newer uplink replaces one still waiting
static adcs_tle_t uplinked_tle;
static bool uplinked_tle_waiting = false;

status_t adcs_uplink_tle(const adcs_tle_t *const tle) {
    if (tle == NULL) {
        return ERROR_BAD_ARGS;
    }
    taskENTER_CRITICAL();
    uplinked_tle = *tle;
    uplinked_tle_waiting = true;
    taskEXIT_CRITICAL();

    command_t cmd = {.target = p_adcs_task, .operation = OPERATION_ADCS_UPDATE_PARAMS, .data_type = CMD_DATA_NONE, .result = PROCESSING};
    return enqueue_command(&cmd);
}

// ADCS_UPDATE_PARAMS: the TLE uplinked with it, decoded by uplink_parse.c (the one place that knows its layout).
// offer_tle() checks it; adcs_persist saves it only once body() has accepted it, so a bad TLE is never saved.
static status_t exec_update_params(void) {
    adcs_tle_t tle;
    taskENTER_CRITICAL();
    const bool waiting = uplinked_tle_waiting;
    tle = uplinked_tle;
    uplinked_tle_waiting = false;
    taskEXIT_CRITICAL();
    if (!waiting) {
        return SUCCESS; // two uplinked TLEs in a row: the first command already ran the newer one
    }
    return offer_tle(&tle);
}

// body() runs B-dot only in detumble-only mode or during a B-dot override
static void apply_detumble_only(void) {
    body_set_detumble_only(adcs_mode == ADCS_MODE_DETUMBLE_ONLY || override_kind == UPLINK_ADCS_OVERRIDE_BDOT);
}

static void set_mode(const adcs_mode_t mode) {
    adcs_mode = mode;
    apply_detumble_only();
    info("adcs: mode set to %s\n", mode == ADCS_MODE_DETUMBLE_ONLY ? "detumble only" : "do point");
}

// SET_ADCS_CONFIG: new sensor maps and / or coil configuration. body_set_sensor_maps() checks the maps (and changes
// nothing if either is bad), so a bad command changes nothing at all; a good one is saved to MRAM
static status_t exec_set_config(const command_t *const p_cmd) {
    const uint8_t *const data = uplink_data(p_cmd);
    if (data == NULL) {
        return ERROR_BAD_ARGS;
    }
    uplink_adcs_config_t config;
    uplink_decode_adcs_config(data, &config);

    const bool set_mag = (config.apply & UPLINK_ADCS_CONFIG_MAG_MAP) != 0u;
    const bool set_gyro = (config.apply & UPLINK_ADCS_CONFIG_GYRO_MAP) != 0u;
    if ((set_mag || set_gyro) && !body_set_sensor_maps(set_mag ? config.mag_map : NULL, set_gyro ? config.gyro_map : NULL)) {
        warning("adcs: rejected uplinked sensor maps\n");
        return ERROR_BAD_ARGS;
    }
    if ((config.apply & UPLINK_ADCS_CONFIG_COIL) != 0u) {
        set_coil_config_bits(config.coil_config & UPLINK_ADCS_COIL_CONFIG_MASK);
    }
    info("adcs: ground config applied (apply 0x%x, coils 0x%x)\n", (unsigned)config.apply, (unsigned)coil_config_bits());
    save_config();
    return SUCCESS;
}

static void end_override(void) {
    if (override_kind != UPLINK_ADCS_OVERRIDE_CANCEL) {
        info("adcs: override %u ended\n", (unsigned)override_kind);
    }
    override_kind = UPLINK_ADCS_OVERRIDE_CANCEL;
    apply_detumble_only();
}

// ADCS_OVERRIDE: start (or replace, or cancel) a timed override
static status_t exec_override(const command_t *const p_cmd) {
    const uint8_t *const data = uplink_data(p_cmd);
    if (data == NULL) {
        return ERROR_BAD_ARGS;
    }
    uplink_adcs_override_t override;
    uplink_decode_adcs_override(data, &override);
    if (override.kind >= UPLINK_ADCS_OVERRIDE_KIND_COUNT || override.minutes > UPLINK_ADCS_OVERRIDE_MAX_MINUTES) {
        return ERROR_BAD_ARGS; // uplink_packet_parse() already rejects these; checked again as the data is re-read
    }
    end_override();
    if (override.kind == UPLINK_ADCS_OVERRIDE_CANCEL || override.minutes == 0u) {
        return SUCCESS;
    }
    override_kind = override.kind;
    override_start_ticks = xTaskGetTickCount();
    override_length_ticks = (TickType_t)override.minutes * 60u * configTICK_RATE_HZ;
    apply_detumble_only();
    info("adcs: override %u for %u min\n", (unsigned)override.kind, (unsigned)override.minutes);
    return SUCCESS;
}

command_t get_adcs_do_point_command(void) {
    return (command_t){
        .target = p_adcs_task,
        .operation = OPERATION_ADCS_DO_POINT,
        .data_type = CMD_DATA_NONE,
        .result = PROCESSING,
    };
}

command_t get_adcs_detumble_only_command(void) {
    return (command_t){
        .target = p_adcs_task,
        .operation = OPERATION_ADCS_DETUMBLE_ONLY,
        .data_type = CMD_DATA_NONE,
        .result = PROCESSING,
    };
}

command_t get_adcs_set_tle_command(const adcs_tle_t *const tle) {
    return (command_t){
        .target = p_adcs_task,
        .operation = OPERATION_ADCS_SET_TLE,
        .data.adcs_tle = tle,
        .data_type = CMD_DATA_ADCS_TLE,
        .result = PROCESSING,
    };
}

command_t get_adcs_set_utc_command(const uint32_t unix_time) {
    return (command_t){
        .target = p_adcs_task,
        .operation = OPERATION_ADCS_SET_UTC,
        .data.unix_time = unix_time,
        .data_type = CMD_DATA_UNIX_TIME,
        .result = PROCESSING,
    };
}

// SET_ADCS_CONFIG and ADCS_OVERRIDE (uplink_parse.h has their formats) arrive as CMD_DATA_ADCS_UPLINK commands, a copy
// of their uplinked bytes, and are decoded here
void exec_command_adcs(command_t *const p_cmd) {
    if (p_cmd->target != p_adcs_task) {
        fatal("adcs: command target is not adcs! target: %d operation: %d\n", p_cmd->target, p_cmd->operation);
    }

    switch (p_cmd->operation) {
        case OPERATION_ADCS_DO_POINT:
            set_mode(ADCS_MODE_DO_POINT);
            p_cmd->result = SUCCESS;
            break;
        case OPERATION_ADCS_DETUMBLE_ONLY:
            set_mode(ADCS_MODE_DETUMBLE_ONLY);
            p_cmd->result = SUCCESS;
            break;
        case OPERATION_ADCS_SET_TLE:
            p_cmd->result = offer_tle(p_cmd->data.adcs_tle);
            break;
        case OPERATION_ADCS_SET_UTC:
            // Ground time only: the UHF task (timestamp of every ground station packet) and the SET_UNIX_TIME uplink
            // (uplink_commands.c) send this. It makes the clock trusted (time_from_ground), so nothing else may send it
            // (the PLANT_SIM mock does, standing in for the ground)
            p_cmd->result = set_ground_time(p_cmd->data.unix_time);
            break;
        case OPERATION_ADCS_UPDATE_PARAMS:
            // An uplinked TLE, waiting in uplinked_tle (see adcs_uplink_tle())
            p_cmd->result = exec_update_params();
            break;
        case OPERATION_ADCS_SET_CONFIG:
            p_cmd->result = exec_set_config(p_cmd);
            break;
        case OPERATION_ADCS_OVERRIDE:
            p_cmd->result = exec_override(p_cmd);
            break;
        case OPERATION_SET_UNIX_TIME:
        case OPERATION_SET_ADCS_OP_MODE:
        case OPERATION_SET_KEPLER_COEFF:
            // No longer sent to ADCS (uplink_commands.c turns the first two into ADCS_SET_UTC / ADCS_DO_POINT /
            // ADCS_DETUMBLE_ONLY and drops Kepler). A ground command must never reboot the satellite, so not fatal
            warning("adcs: operation %d is not sent to ADCS any more, ignored\n", p_cmd->operation);
            p_cmd->result = ERROR_BAD_ARGS;
            break;
        default:
            fatal("adcs: Invalid operation! target: %d operation: %d\n", p_cmd->target, p_cmd->operation);
            break;
    }
}

/* ---------- CONTROL ---------- */

void adcs_compute_currents(const float *const last_mag, const float *const mag, const float *const gyro, const float *const photodiodes,
                           const float dt, float *const currents) {
    // body() does all of the control, in both modes: B-dot detumbling (with its own coil quiet period, before the first
    // TLE, without trusted UTC, and with a failed gyro), the hand-off, pointing, and dropping back to B-dot on a fault
    // or in detumble-only mode. Its currents are used as they are.
    if (override_kind != UPLINK_ADCS_OVERRIDE_CANCEL &&
        (TickType_t)(xTaskGetTickCount() - override_start_ticks) >= override_length_ticks) {
        end_override();
    }

    int unix_time = 0;
    int jd_scalar = 0;
    float jd_frac = 0.0f;
    // Only ground-set time is trusted (see time_from_ground); a clock restored at boot is not
    const bool time_valid = time_from_ground && adcs_get_time(&unix_time, &jd_scalar, &jd_frac) == SUCCESS;

    // static: the counters struct is a few hundred bytes, and the ADCS task's stack is tight (see adcs_task.h)
    static body_sensor_rejects_t before;
    static body_sensor_rejects_t after;
    body_get_sensor_rejects(&before);
    // Without trusted UTC, body() leaves a pending TLE untouched, so it stays pending until the time is set
    body(last_mag, mag, gyro, photodiodes, adcs_get_tle_update(), unix_time, jd_scalar, jd_frac, time_valid, dt, currents);
    body_get_sensor_rejects(&after);
    resolve_pending_tle(&before, &after);

    // Dipole-off override: body() keeps running (its estimate stays current), but its currents aren't driven
    if (override_kind == UPLINK_ADCS_OVERRIDE_DIPOLE_OFF) {
        currents[0] = currents[1] = currents[2] = 0.0f;
    }
}

/* ---------- SENSORS ---------- */

static void handle_read_failure(const device_id_t device, const char *const name) {
    warning("adcs: %s read failed\n", name);
    // The device may have failed: its check runs again, and disables it if it fails
    if (device_report_failure(device)) {
        warning("adcs: %s device check failed after read failure\n", name);
        sensor_fault = true;
    }
}

// Commanding a single measurement here means that it only happens while the magnetorquers are off
static status_t read_magnetometer_single(mag_raw_reading_t *const raw, mag_data_t *const reading) {
    // The gain is only set once the device check has passed
    if (!check_device(MAGNETOMETER_ID)) {
        return ERROR_NOT_READY;
    }

    status_t result = mag_modify_interrupts(RM3100_DISABLED, RM3100_SINGLE);
    if (result != SUCCESS) {
        return result;
    }

    os_delay_ms(ADCS_MAG_CONVERSION_MS);
    result = magnetometer_read(raw, reading);
    for (size_t i = 0; result == ERROR_NOT_READY && i < ADCS_MAG_MAX_EXTRA_CHECKS; i++) {
        os_delay_ms(1);
        result = magnetometer_read(raw, reading);
    }
    return result;
}

status_t adcs_read_magnetometer(float *const mag_tesla) {
    mag_raw_reading_t raw;
    mag_data_t reading;
    const status_t result = read_magnetometer_single(&raw, &reading);

    if (result != SUCCESS) {
        handle_read_failure(MAGNETOMETER_ID, "magnetometer");
        for (size_t i = 0; i < 3; i++) {
            mag_tesla[i] = NAN;
        }
        return result;
    }

    // The beacon's magnetometer fields (raw counts and uT, in the sensor's own axes); a failed read keeps the last good
    telemetry_update_magnetometer_readings(&raw, &reading);

    // Left in the magnetometer's own [U8, U9, U10] axes: body() maps them to the body frame itself (sensor_frames.h)
    mag_tesla[0] = reading.x * MICROTESLA_TO_TESLA;
    mag_tesla[1] = reading.y * MICROTESLA_TO_TESLA;
    mag_tesla[2] = reading.z * MICROTESLA_TO_TESLA;
    return SUCCESS;
}

status_t adcs_read_gyro(float *const gyro_rad_s) {
    // Since the last good reading (or the first flagged one): flagged frames only count as a failure after the grace
    static TickType_t good_or_reported;
    static uint32_t flagged_streak;
    // Flagged readings since the last report, and when that was (0: no warning yet this boot)
    static uint32_t flagged_unreported;
    static TickType_t last_report;

    SCH1_result_t reading;
    const status_t result = gyro_read(&reading);

    const TickType_t now = xTaskGetTickCount();
    if (last_report != 0 && flagged_unreported != 0 && now - last_report >= pdMS_TO_TICKS(ADCS_GYRO_FLAGGED_REPORT_MS)) {
        info("adcs: gyro flagged %lu readings in the last %lu s\n", (unsigned long)flagged_unreported,
             (unsigned long)((now - last_report) / configTICK_RATE_HZ));
        flagged_unreported = 0;
        last_report = now;
    }

    if (result != SUCCESS) {
        telemetry_update_gyro_data(NULL);
        if (result != ERROR_READ_FAILED) {
            handle_read_failure(GYROSCOPE_ID, "gyro");
        } else {
            if (last_report == 0) {
                warning("adcs: gyro flagged its readings (frame and status bits in the debug log), skipping them\n");
                last_report = now;
            } else {
                flagged_unreported++;
            }
            if (flagged_streak++ == 0) {
                good_or_reported = good_or_reported == 0 ? now : good_or_reported;
            }
            if (now - good_or_reported > pdMS_TO_TICKS(ADCS_GYRO_FLAGGED_GRACE_MS)) {
                handle_read_failure(GYROSCOPE_ID, "gyro");
                good_or_reported = now;
            }
        }
        for (size_t i = 0; i < 3; i++) {
            gyro_rad_s[i] = NAN;
        }
        return result;
    }
    flagged_streak = 0;
    good_or_reported = now;
    telemetry_update_gyro_data(&reading);

    // Left in the gyro chip's own axes: body() maps them to the body frame itself (sensor_frames.h)
    for (size_t i = 0; i < 3; i++) {
        gyro_rad_s[i] = reading.Rate1[i] * DEG_TO_RAD;
    }
    return SUCCESS;
}

status_t adcs_read_photodiodes(float *const photodiodes) {
    uint16_t codes[PHD_COUNT];
    const status_t result = phd_read_all(codes);

    if (result != SUCCESS) {
        handle_read_failure(PHOTODIODE_ID, "photodiode");
        memset(photodiodes, 0, NUM_DIODES * sizeof(float));
        return result;
    }

    // The beacon's raw photodiode codes; a failed read keeps the last good ones
    telemetry_update_photodiode_data(codes);

    // codes[n] is PHD_n, which is the PMB's photodiode n + 1: the boards number photodiodes from 1 and the code from 0.
    // PMB PDn leaves on PMB J2 pin n, which meets compute board J13 pin n, which is PHD_(n-1) (PVDXdevref boards/
    // adcs-pmb, compute-board/compute4layer). adcs-c numbers PHOTODIODES the same way (index 0 = physical pin 1), so
    // codes[n] goes with PHOTODIODES[n] as is.
    // TODO(blocked on hardware team): confirm that MIN/MAX_READING are in volts
    for (size_t i = 0; i < NUM_DIODES; i++) {
        photodiodes[i] = (float)codes[i] / PHD_ADC_FS * PHD_VREF_V;
    }
    return SUCCESS;
}

// A failed read is all zeros, which would look like eclipse, so it restarts the count instead of counting towards one
void adcs_update_sunlight(const float *const photodiodes, const bool photodiodes_valid) {
    float sun_vector[3];
    if (!photodiodes_valid || get_vec_from_photodiode_readings(photodiodes, sun_vector) == in_sunlight) {
        sunlight_disagree_steps = 0;
        return;
    }

    if (++sunlight_disagree_steps >= ADCS_SUNLIGHT_DEBOUNCE_STEPS) {
        in_sunlight = !in_sunlight;
        sunlight_disagree_steps = 0;
        info("adcs: %s\n", in_sunlight ? "entered sunlight" : "entered eclipse");
    }
}

// For the flatsat test rig (flatsat-hil/hil/tests/test_real_devices.py), every ADCS_SENSOR_LOG_STEPS steps, in nT and
// mrad/s as integers (the log has no %f). Skipped while the magnetometer reading is missing (NaN after a failed read,
// which has already logged a warning); a gyro reading ADCS skips (flagged by the sensor, or a failed read) is logged as
// "flagged"
static void adcs_log_sensors(const float *const mag_tesla, const float *const gyro_rad_s) {
    static uint32_t steps = 0;
    if (++steps < ADCS_SENSOR_LOG_STEPS) {
        return;
    }
    steps = 0;
    if (!isfinite(mag_tesla[0]) || !isfinite(mag_tesla[1]) || !isfinite(mag_tesla[2])) {
        return;
    }
    if (!isfinite(gyro_rad_s[0]) || !isfinite(gyro_rad_s[1]) || !isfinite(gyro_rad_s[2])) {
        debug("adcs: mag [%ld,%ld,%ld] nT, gyro flagged\n", lroundf(mag_tesla[0] * 1e9f), lroundf(mag_tesla[1] * 1e9f),
              lroundf(mag_tesla[2] * 1e9f));
        return;
    }
    debug("adcs: mag [%ld,%ld,%ld] nT, gyro [%ld,%ld,%ld] mrad/s\n", lroundf(mag_tesla[0] * 1e9f), lroundf(mag_tesla[1] * 1e9f),
          lroundf(mag_tesla[2] * 1e9f), lroundf(gyro_rad_s[0] * 1e3f), lroundf(gyro_rad_s[1] * 1e3f), lroundf(gyro_rad_s[2] * 1e3f));
}

void adcs_read_sensors(float *const mag_tesla, float *const gyro_rad_s, float *const photodiodes) {
    sensor_fault = false;
    adcs_read_magnetometer(mag_tesla);
    adcs_read_gyro(gyro_rad_s);
    adcs_update_sunlight(photodiodes, adcs_read_photodiodes(photodiodes) == SUCCESS);
    adcs_log_sensors(mag_tesla, gyro_rad_s);
}

/* ---------- ACTUATORS, TELEMETRY AND STATE MACHINE ---------- */

void adcs_drive_magnetorquers(const float *const currents) {
    // The fuel gauges' pack temperature stands in for the coils'. Without it, the duty isn't corrected.
    float temp_c = MTQ_REFERENCE_TEMP_C;
    (void)fuel_gauge_get_temperature(&temp_c);
    const float resistance_scale = 1.0f + MTQ_COIL_TEMP_COEFF_PER_C * (temp_c - MTQ_REFERENCE_TEMP_C);

    float duty[3];
    for (size_t i = 0; i < 3; i++) {
        duty[i] = isfinite(currents[i]) ? currents[i] * resistance_scale / MTQ_FULL_DUTY_CURRENT_A[i] : 0.0f;
        // The temperature correction can ask for a little over full; the driver would clamp it anyway, and the log
        // below should show what the coils actually get
        duty[i] = duty[i] > 1.0f ? 1.0f : duty[i] < -1.0f ? -1.0f : duty[i];
    }

    // TODO(blocked on hardware team): confirm positive duty gives a positive moment; a reversed coil makes B-dot spin us up
    mtq_set_all(duty[0], duty[1], duty[2]);
    // In thousandths: the logging printf has no %f
    debug("adcs: magnetorquer duty [x,y,z]: [%ld,%ld,%ld]/1000 at %ld mC\n", (long)(duty[0] * 1000.0f), (long)(duty[1] * 1000.0f),
          (long)(duty[2] * 1000.0f), (long)(temp_c * 1000.0f));
}

// Saturate instead of wrapping, so a full counter reads as "at least this many"
static uint16_t sat_u16(unsigned int value) { return value > UINT16_MAX ? UINT16_MAX : (uint16_t)value; }
static uint8_t sat_u8(unsigned int value) { return value > UINT8_MAX ? UINT8_MAX : (uint8_t)value; }
// Rounds to the nearest integer and saturates at +-INT16_MAX; NaN is sent as 0
static int16_t sat_i16(const float value) {
    if (isnan(value)) {
        return 0;
    }
    if (value >= (float)INT16_MAX) {
        return INT16_MAX;
    }
    if (value <= -(float)INT16_MAX) {
        return -INT16_MAX;
    }
    return (int16_t)lroundf(value);
}

// The calibration and ground-set configuration adcs-c is actually using (see tel_adcs_data_t for the encodings)
static void adcs_fill_config(tel_adcs_data_t *const telemetry) {
    float mag_bias_T[3];
    if (body_get_mag_bias(mag_bias_T)) {
        telemetry->flags2 |= TEL_ADCS_FLAG2_MAG_BIAS_APPLIED;
    }
    // Sent even while not applied, so the ground can watch the estimate converge
    for (size_t i = 0; i < 3; i++) {
        telemetry->mag_bias_nT[i] = sat_i16(mag_bias_T[i] * TESLA_TO_NANOTESLA);
    }

    telemetry->coil_config = coil_config_bits();
    body_get_sensor_maps(telemetry->mag_map, telemetry->gyro_map);

    if (override_kind == UPLINK_ADCS_OVERRIDE_BDOT) {
        telemetry->flags2 |= TEL_ADCS_FLAG2_OVERRIDE_BDOT;
    } else if (override_kind == UPLINK_ADCS_OVERRIDE_DIPOLE_OFF) {
        telemetry->flags2 |= TEL_ADCS_FLAG2_OVERRIDE_DIPOLE_OFF;
    }
    if (config_save_pending) {
        telemetry->flags2 |= TEL_ADCS_FLAG2_CONFIG_SAVE_PENDING;
    }
}

// The compact form of body()'s sensor and input checks (see tel_adcs_data_t)
static void adcs_fill_rejects(tel_adcs_data_t *const telemetry) {
    body_sensor_rejects_t rejects;
    body_get_sensor_rejects(&rejects);

    telemetry->rej_gyro_stuck = sat_u16(rejects.gyro_stuck);
    telemetry->rej_gyro_spike = sat_u16(rejects.gyro_spike);
    telemetry->rej_mag_stuck = sat_u16(rejects.mag_stuck);
    telemetry->rej_mag_norm = sat_u16(rejects.mag_norm);
    telemetry->rej_mag_nan = sat_u16(rejects.mag_nan);
    telemetry->rej_innovation_gated = sat_u16(rejects.innovation_gated);
    telemetry->rej_null_ptr = sat_u16(rejects.null_ptr);
    telemetry->rej_bad_dt = sat_u16(rejects.bad_dt);

    unsigned int pd_total = 0;
    uint32_t mask = 0;
    for (size_t k = 0; k < NUM_DIODES; k++) {
        // Sum without overflowing: once past UINT16_MAX it only needs to stay there
        pd_total = pd_total > UINT16_MAX ? pd_total : pd_total + (rejects.pd_rejected[k] > UINT16_MAX ? UINT16_MAX : rejects.pd_rejected[k]);
        if (rejects.pd_rejects_streak[k] >= TEL_ADCS_PD_FAILING_TICKS) {
            mask |= (uint32_t)1u << k;
        }
    }
    telemetry->rej_pd_total = sat_u16(pd_total);
    telemetry->pd_failing_mask = mask;

    telemetry->tle_accepted = sat_u8(rejects.tle_accepted);
    telemetry->tle_rejected = sat_u8(rejects.tle_rejected);
    telemetry->tle_last_reject = sat_u8(rejects.tle_last_reject);
    telemetry->orbit_fail_streak = sat_u16(rejects.orbit_fail_streak);
    telemetry->orbit_fail_reason = sat_u8(rejects.orbit_fail_reason);
    telemetry->gyro_fail_streak = sat_u16(rejects.gyro_fail_streak);
    telemetry->rej_mag_gyro_mismatch = sat_u16(rejects.mag_gyro_mismatch);
    if (rejects.bdot_spinup != 0u) {
        telemetry->flags |= TEL_ADCS_FLAG_BDOT_SPINUP;
    }
}

void adcs_publish_telemetry(void) {
    tel_adcs_data_t telemetry = {0};

    // body() runs in both modes, so these stay live in detumble only too
    float q_body_to_eci[4];
    const bool attitude_valid = body_get_attitude(q_body_to_eci);
    if (attitude_valid) {
        quat2rotationvec(q_body_to_eci, telemetry.attitude);
        telemetry.flags |= TEL_ADCS_FLAG_ATTITUDE_VALID;
    }
    if (body_get_position(telemetry.position)) {
        telemetry.flags |= TEL_ADCS_FLAG_POSITION_VALID;
    } else {
        memset(telemetry.position, 0, sizeof(telemetry.position));
    }
    body_get_gyro_bias(telemetry.gyro_bias);
    // All zeros while the attitude isn't initialized (TEL_ADCS_FLAG_ATTITUDE_VALID clear), so the return is not needed
    (void)body_get_covariance_diag(telemetry.covariance_diag);

    adcs_tle_t tle;
    if (body_get_tle(tle.mean, &tle.bstar, &tle.epoch_jd)) {
        telemetry.flags |= TEL_ADCS_FLAG_TLE_LOADED;
        const double epoch_unix_time = (tle.epoch_jd - UNIX_EPOCH_JD) * SECONDS_PER_DAY;
        telemetry.tle_epoch_unix_time = epoch_unix_time > 0.0 && epoch_unix_time < 4294967296.0 ? (uint32_t)epoch_unix_time : 0;
    }

    uint32_t utc;
    if (utc_get(&utc) == SUCCESS) {
        telemetry.flags |= TEL_ADCS_FLAG_UTC_VALID;
    }
    // UTC_VALID alone may be the clock restored from MRAM; body() only trusts it with this set too
    if (time_from_ground) {
        telemetry.flags |= TEL_ADCS_FLAG_TIME_FROM_GROUND;
    }
    if (adcs_mode == ADCS_MODE_DO_POINT && body_is_pointing()) {
        telemetry.flags |= TEL_ADCS_FLAG_POINTING;
    }
    if (in_sunlight) {
        telemetry.flags |= TEL_ADCS_FLAG_IN_SUNLIGHT;
    }
    telemetry.opmode = (uint8_t)adcs_mode;
    const int filter_resets = body_get_filter_resets();
    telemetry.filter_resets = filter_resets > UINT16_MAX ? UINT16_MAX : (uint16_t)filter_resets;
    adcs_fill_rejects(&telemetry);
    adcs_fill_config(&telemetry);

    // The beacon's magnetorquer duty: what the driver last applied, after its clamping (0 while the coils are off)
    const mag_torque_input_t duty = {.x = mtq_get_duty(MTQ_X), .y = mtq_get_duty(MTQ_Y), .z = mtq_get_duty(MTQ_Z)};
    telemetry_update_magnetorquer_data(&duty);

    taskENTER_CRITICAL();
    telemetry_snapshot = telemetry;
    taskEXIT_CRITICAL();
    // The beacon is built from the telemetry cache, so this is what gets the ADCS section downlinked
    telemetry_update_adcs_data(&telemetry);

    debug("adcs: mode: %d, pointing: %d, attitude valid: %d, filter resets: %d, min free stack: %lu words\n", adcs_mode, body_is_pointing(),
          attitude_valid, body_get_filter_resets(), (unsigned long)uxTaskGetStackHighWaterMark(NULL));
}

void adcs_get_telemetry(tel_adcs_data_t *const telemetry) {
    taskENTER_CRITICAL();
    *telemetry = telemetry_snapshot;
    taskEXIT_CRITICAL();
}

void adcs_update_state_inputs(void) {
    static input_update_data_t adcs_inputs = {
        .input_update_bitmask =
            INPUT_UPDATE_BIT(ADCS_POINTING_UPDATE) | INPUT_UPDATE_BIT(ADCS_SENSOR_FAULT_UPDATE) | INPUT_UPDATE_BIT(SUNLIGHT_STATUS_UPDATE),
    };
    static bool sent_pointing = false;
    static bool sent_sensor_fault = false;
    static bool sent_sunlight = false;

    const bool pointing = adcs_mode == ADCS_MODE_DO_POINT && body_is_pointing();
    if (pointing == sent_pointing && sensor_fault == sent_sensor_fault && in_sunlight == sent_sunlight) {
        return;
    }

    adcs_inputs.new_values.adcs_pointing = pointing;
    adcs_inputs.new_values.adcs_sensor_fault = sensor_fault;
    adcs_inputs.new_values.in_sunlight = in_sunlight;
    command_t cmd = get_state_input_update_command(&adcs_inputs);
    // If the task manager's queue is full, this tries again on the next step
    if (enqueue_command(&cmd) == SUCCESS) {
        sent_pointing = pointing;
        sent_sensor_fault = sensor_fault;
        sent_sunlight = in_sunlight;
    }
}
