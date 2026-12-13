/**
 * adcs_polarity_test.c
 *
 * Sensor and magnetorquer polarity test, built with `make dev ADCS_POLARITY_TEST=1`. It replaces the ADCS control loop:
 * body() and adcs_drive_magnetorquers() never run, so B-dot can't drive the coils. The sensors are read as in flight
 * (adcs_read_magnetometer_ut(), adcs_read_gyro_full()) and printed as plain CSV on the log channel (RTT channel 1),
 * one line per write, for the polarity plan's magnetometer, gyro, magnetorquer and gyro bias/noise tests.
 *
 * Coil sequence mode (the default), one sample every POLARITY_SAMPLE_MS (5 Hz):
 *   MAG,t_ms,u8_uT,u9_uT,u10_uT,bx_uT,by_uT,bz_uT,norm_uT        every sample
 *   GYR,t_ms,gx_dps,gy_dps,gz_dps,wx_dps,wy_dps,wz_dps,temp_C    every sample
 *   MAGAVG / GYRAVG, the same columns averaged over the last 1 s  once a second
 *   MTQ,t_ms,step,duty_x,duty_y,duty_z                           at each step change (step is OFF, POS or NEG)
 *   MTQNEXT,t_ms,step,seconds                                    each second for the last few before POS or NEG
 * The sequence, repeated forever on POLARITY_AXIS: OFF 10 s, POS (+POLARITY_DUTY) 5 s, OFF 10 s, NEG 5 s.
 * As in flight, the coils are held off in STATE_LOW_POWER_IDLE: the step column reads LOWPOWER and the duties 0 until
 * it ends (the sequence keeps its timing meanwhile, and its current step is applied again when it does).
 *
 * Sensors-only mode (POLARITY_SENSORS_ONLY): the coils stay off and only the MAG, GYR, MAGAVG and GYRAVG lines above are
 * printed, at the same rates, forever. For the magnetometer and gyro tests, where the satellite is turned by hand.
 *
 * Magnetorquer toggle mode (POLARITY_MTQ_TOGGLE, built with `make dev MTQ=X|Y|Z`): for an external magnetometer. No
 * sensor is read; POLARITY_AXIS is driven at +POLARITY_DUTY for POLARITY_MTQ_TOGGLE_S (15 s), then off for as long,
 * repeated for the whole run. Only the MTQ line (ON or OFF) at each change and the MTQNEXT countdown before it print.
 * With POLARITY_MTQ_READ_MAG (`READ_MAG=1`) the built-in magnetometer is read too: MAG every sample and MAGAVG every
 * second, as in the coil sequence (the gyro is still not read).
 *
 * Gyro bias/noise mode (POLARITY_GYRO_BIAS): the coils stay off and only GYR lines are printed, every
 * POLARITY_GYRO_SAMPLE_MS (10 Hz) for POLARITY_GYRO_DURATION_S, then a "# done" line.
 *
 * u8/u9/u10 and gx/gy/gz are the chips' own axes, exactly as the drivers return them. bx..bz and wx..wz are the same
 * readings put through adcs-c's mag_sensor_to_body() / gyro_sensor_to_body() with the as-built maps (sensor_frames.h).
 * Unreadable values print as "nan". Lines starting with '#' are comments (the configuration and column headers).
 *
 * Capture with `tools/rtt.sh start` (or scripts/rtt_logs.py), then keep only the data. info() and warning() put their
 * color reset after the newline, so strip escape codes first or the line after each warning is lost:
 *   sed 's/\x1b\[[0-9;]*m//g' /tmp/pvdxos-rtt.log | grep -E '^(#|MAG|GYR|MTQ)' > run.csv
 *
 * Created: December 9, 2026
 * Authors: Zach Mahan
 */

#ifdef ADCS_POLARITY_TEST

    #if defined(RELEASE)
        #error "ADCS_POLARITY_TEST must never be part of a release (flight) build"
    #endif
    #if defined(PLANT_SIM)
        #error "ADCS_POLARITY_TEST and PLANT_SIM can't be combined"
    #endif

    #include <math.h>
    #include <stdbool.h>
    #include <stdint.h>
    #include <string.h>

    #include "SEGGER_RTT.h"
    #include "checks/device_checks.h"
    #include "drivers/magnetorquer/magnetorquer_driver.h"
    #include "globals.h"
    #include "libraries/adcs/include/sensor_frames.h"
    #include "libraries/cmd_dispatcher/cmd_dispatcher.h"
    #include "logging.h"
    #include "os_delay.h"
    #include "state_machine.h"
    #include "states.h"
    #include "task_list.h"
    #include "tasks/adcs/adcs_task.h"
    #include "tasks/cfdp/uplink_commands.h"
    #include "watchdog_task.h"

/* ---------- CONFIGURATION: edit here, or pass with make, e.g. make dev ADCS_POLARITY_TEST=1 POLARITY_AXIS=Y ---------- */

// Uncomment for the gyro bias/noise test instead of the coil sequence (or build with POLARITY_MODE=gyro)
// #define POLARITY_GYRO_BIAS

// Uncomment to print the magnetometer and gyro with the coils always off (or build with POLARITY_MODE=sensors)
// #define POLARITY_SENSORS_ONLY

// Defined by `make dev MTQ=X|Y|Z`: toggle one coil on/off with no sensor reads (for an external magnetometer)
// #define POLARITY_MTQ_TOGGLE

    #if defined(POLARITY_GYRO_BIAS) + defined(POLARITY_SENSORS_ONLY) + defined(POLARITY_MTQ_TOGGLE) > 1
        #error "Only one of POLARITY_GYRO_BIAS, POLARITY_SENSORS_ONLY and POLARITY_MTQ_TOGGLE can be defined"
    #endif
    #if !defined(POLARITY_GYRO_BIAS) && !defined(POLARITY_SENSORS_ONLY) && !defined(POLARITY_MTQ_TOGGLE)
        #define POLARITY_COIL_SEQUENCE
    #endif
    #if defined(POLARITY_MTQ_READ_MAG) && !defined(POLARITY_MTQ_TOGGLE)
        #error "POLARITY_MTQ_READ_MAG (READ_MAG=1) only goes with POLARITY_MTQ_TOGGLE (MTQ=X|Y|Z)"
    #endif
    // Which sensors this build reads
    #if defined(POLARITY_COIL_SEQUENCE) || defined(POLARITY_SENSORS_ONLY) || defined(POLARITY_MTQ_READ_MAG)
        #define POLARITY_READS_MAG
    #endif
    #ifndef POLARITY_MTQ_TOGGLE
        #define POLARITY_READS_GYRO
    #endif

    // The coil the sequence drives: MTQ_X, MTQ_Y or MTQ_Z. Re-aim the satellite between axes.
    #ifndef POLARITY_AXIS
        #define POLARITY_AXIS MTQ_X
    #endif

    // Duty of the POS / NEG steps, in (0, 1]. Only go to 1.0 once the hardware lead has OKed a 5 s on-time at full
    // current (0.156 A on X and Y, 0.104 A on Z).
    #ifndef POLARITY_DUTY
        #define POLARITY_DUTY 0.5f
    #endif

    #define POLARITY_SAMPLE_MS 200u // coil sequence and sensors-only sample period (5 Hz)
    #define POLARITY_AVG_MS 1000u   // MAGAVG / GYRAVG window
    #define POLARITY_OFF_S 10u
    #define POLARITY_ON_S 5u
    #define POLARITY_WARN_S 3u             // MTQNEXT countdown before each ON step
    #define POLARITY_MTQ_TOGGLE_S 15u      // MTQ=X|Y|Z: seconds on, then seconds off
    #define POLARITY_GYRO_SAMPLE_MS 100u   // gyro bias sample period (10 Hz)
    #define POLARITY_GYRO_DURATION_S 1800u // 30 min

    // Other tasks' info and debug output shares the channel; quieting it keeps the RTT buffer from overflowing (a line
    // that doesn't fit is dropped whole). Warnings still print. Set to 0 to keep the normal log level.
    #ifndef POLARITY_QUIET_OTHER_LOGS
        #define POLARITY_QUIET_OTHER_LOGS 1
    #endif

    #define POLARITY_SAMPLES_PER_S (1000u / POLARITY_SAMPLE_MS)
    #define POLARITY_AVG_SAMPLES (POLARITY_AVG_MS / POLARITY_SAMPLE_MS)

// Averaging windows never straddle a step change, since every step is a whole number of windows
_Static_assert(1000u % POLARITY_SAMPLE_MS == 0, "POLARITY_SAMPLE_MS must divide 1 s");
_Static_assert(POLARITY_AVG_MS % POLARITY_SAMPLE_MS == 0, "POLARITY_SAMPLE_MS must divide POLARITY_AVG_MS");
_Static_assert((POLARITY_OFF_S * 1000u) % POLARITY_AVG_MS == 0 && (POLARITY_ON_S * 1000u) % POLARITY_AVG_MS == 0,
               "each step must be a whole number of averaging windows");
_Static_assert(POLARITY_WARN_S < POLARITY_OFF_S, "the countdown must fit in the OFF step");
_Static_assert((POLARITY_MTQ_TOGGLE_S * 1000u) % POLARITY_AVG_MS == 0, "each toggle step must be whole averaging windows");
_Static_assert(POLARITY_WARN_S < POLARITY_MTQ_TOGGLE_S, "the countdown must fit in a toggle step");
// At build time, not run time: a fatal() here would reboot into the same image and fail again, forever
_Static_assert(POLARITY_DUTY > 0.0f && POLARITY_DUTY <= 1.0f, "POLARITY_DUTY must be in (0, 1]");
_Static_assert(1000u % POLARITY_GYRO_SAMPLE_MS == 0, "POLARITY_GYRO_SAMPLE_MS must divide 1 s");

/* ---------- CSV LINES ---------- */

    #define LINE_MAX_LEN 192

typedef struct {
    char buf[LINE_MAX_LEN];
    size_t len;
} line_t;

static void line_char(line_t *const line, const char c) {
    if (line->len < LINE_MAX_LEN - 1) { // keeps room for the '\n'
        line->buf[line->len++] = c;
    }
}

static void line_str(line_t *const line, const char *s) {
    while (*s != '\0') {
        line_char(line, *s++);
    }
}

static void line_u32_digits(line_t *const line, uint32_t value, const unsigned min_digits) {
    char digits[10];
    unsigned n = 0;
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0 && n < sizeof(digits));
    for (unsigned i = n; i < min_digits; i++) {
        line_char(line, '0');
    }
    while (n > 0) {
        line_char(line, digits[--n]);
    }
}

// ",<value>"
static void line_u32(line_t *const line, const uint32_t value) {
    line_char(line, ',');
    line_u32_digits(line, value, 1);
}

// ",<value>" with a fixed number of decimals (at most 6), or ",nan". SEGGER's printf has no %f.
static void line_fixed(line_t *const line, const float value, const unsigned decimals) {
    static const uint32_t SCALE[] = {1u, 10u, 100u, 1000u, 10000u, 100000u, 1000000u};
    line_char(line, ',');
    if (!isfinite(value) || fabsf(value) >= 1.0e9f || decimals >= sizeof(SCALE) / sizeof(SCALE[0])) {
        line_str(line, "nan");
        return;
    }
    const uint64_t scaled = (uint64_t)((double)fabsf(value) * (double)SCALE[decimals] + 0.5);
    if (value < 0.0f && scaled != 0) {
        line_char(line, '-');
    }
    line_u32_digits(line, (uint32_t)(scaled / SCALE[decimals]), 1);
    if (decimals > 0) {
        line_char(line, '.');
        line_u32_digits(line, (uint32_t)(scaled % SCALE[decimals]), decimals);
    }
}

static uint32_t now_ms(void) {
    return (uint32_t)(((uint64_t)xTaskGetTickCount() * 1000u) / configTICK_RATE_HZ);
}

static void line_begin(line_t *const line, const char *const tag, const uint32_t t_ms) {
    line->len = 0;
    line_str(line, tag);
    line_u32(line, t_ms);
}

// One RTT write per line, so other tasks' output can't land in the middle of it
static void line_send(line_t *const line) {
    line->buf[line->len++] = '\n';
    SEGGER_RTT_Write(LOGGING_RTT_OUTPUT_CHANNEL, line->buf, line->len);
}

static void send_text(const char *const text) {
    line_t line = {.len = 0};
    line_str(&line, text);
    line_send(&line);
}

/* ---------- SAMPLES ---------- */

    #define NUM_COLUMNS 7

    #define MAG_DECIMALS 3  // uT
    #define GYRO_DECIMALS 6 // deg/s (the 20-bit LSB is 1/1600 = 0.000625)
    #define TEMP_DECIMALS 2 // deg C

    #if defined(POLARITY_READS_MAG) || defined(POLARITY_READS_GYRO)
static void send_columns(const char *const tag, const uint32_t t_ms, const float *const columns, const unsigned decimals,
                         const unsigned last_decimals) {
    line_t line;
    line_begin(&line, tag, t_ms);
    for (size_t i = 0; i < NUM_COLUMNS; i++) {
        line_fixed(&line, columns[i], i == NUM_COLUMNS - 1 ? last_decimals : decimals);
    }
    line_send(&line);
}
    #endif // POLARITY_READS_MAG || POLARITY_READS_GYRO

    #ifdef POLARITY_READS_MAG
typedef struct {
    float sum[NUM_COLUMNS];
    uint32_t count[NUM_COLUMNS];
} average_t;

static void average_add(average_t *const avg, const float *const columns) {
    for (size_t i = 0; i < NUM_COLUMNS; i++) {
        if (isfinite(columns[i])) {
            avg->sum[i] += columns[i];
            avg->count[i]++;
        }
    }
}

// Prints the average, then starts a new window
static void average_send(const char *const tag, const uint32_t t_ms, average_t *const avg, const unsigned decimals,
                         const unsigned last_decimals) {
    float columns[NUM_COLUMNS];
    for (size_t i = 0; i < NUM_COLUMNS; i++) {
        columns[i] = avg->count[i] > 0 ? avg->sum[i] / (float)avg->count[i] : NAN;
    }
    send_columns(tag, t_ms, columns, decimals, last_decimals);
    memset(avg, 0, sizeof(*avg));
}

// MAG columns: u8, u9, u10, bx, by, bz, norm (uT)
static void sample_mag(float *const columns) {
    float mag_tesla[3];
    mag_data_t reading;
    if (adcs_read_magnetometer_ut(mag_tesla, &reading) != SUCCESS) {
        for (size_t i = 0; i < NUM_COLUMNS; i++) {
            columns[i] = NAN;
        }
        return;
    }
    const float sensor[3] = {reading.x, reading.y, reading.z};
    float body[3];
    mag_sensor_to_body(sensor, body);
    columns[0] = sensor[0];
    columns[1] = sensor[1];
    columns[2] = sensor[2];
    columns[3] = body[0];
    columns[4] = body[1];
    columns[5] = body[2];
    columns[6] = sqrtf(sensor[0] * sensor[0] + sensor[1] * sensor[1] + sensor[2] * sensor[2]);
}

    #endif // POLARITY_READS_MAG

    #ifdef POLARITY_READS_GYRO

// GYR columns: gx, gy, gz, wx, wy, wz (deg/s), temp (deg C)
static void sample_gyro(float *const columns) {
    float gyro_rad_s[3];
    SCH1_result_t reading;
    if (adcs_read_gyro_full(gyro_rad_s, &reading) != SUCCESS) {
        for (size_t i = 0; i < NUM_COLUMNS; i++) {
            columns[i] = NAN;
        }
        return;
    }
    float body[3];
    gyro_sensor_to_body(reading.Rate1, body);
    columns[0] = reading.Rate1[0];
    columns[1] = reading.Rate1[1];
    columns[2] = reading.Rate1[2];
    columns[3] = body[0];
    columns[4] = body[1];
    columns[5] = body[2];
    columns[6] = reading.Temp;
}

    #endif // POLARITY_READS_GYRO

    #if defined(POLARITY_COIL_SEQUENCE) || defined(POLARITY_SENSORS_ONLY)

static void send_sensor_headers(void) {
    send_text("#MAG,t_ms,u8_uT,u9_uT,u10_uT,bx_uT,by_uT,bz_uT,norm_uT");
    send_text("#GYR,t_ms,gx_dps,gy_dps,gz_dps,wx_dps,wy_dps,wz_dps,temp_C");
    send_text("#MAGAVG and GYRAVG: the same columns, averaged over the last 1 s");
}

// Reads both sensors and prints MAG and GYR, plus MAGAVG and GYRAVG when the sample completes an averaging window.
// `sample_number` counts from 1.
static void sample_and_send(const uint32_t t_ms, const uint32_t sample_number, average_t *const mag_avg, average_t *const gyro_avg) {
    float mag[NUM_COLUMNS];
    float gyro[NUM_COLUMNS];
    sample_mag(mag);
    sample_gyro(gyro);
    send_columns("MAG", t_ms, mag, MAG_DECIMALS, MAG_DECIMALS);
    send_columns("GYR", t_ms, gyro, GYRO_DECIMALS, TEMP_DECIMALS);
    average_add(mag_avg, mag);
    average_add(gyro_avg, gyro);

    if (sample_number % POLARITY_AVG_SAMPLES == 0) {
        average_send("MAGAVG", t_ms, mag_avg, MAG_DECIMALS, MAG_DECIMALS);
        average_send("GYRAVG", t_ms, gyro_avg, GYRO_DECIMALS, TEMP_DECIMALS);
    }
}

    #endif // POLARITY_COIL_SEQUENCE || POLARITY_SENSORS_ONLY

/* ---------- TASK UPKEEP ---------- */

// What the control loop does every step besides control: sensor rechecks, the command queue and the watchdog
static void service(pvdx_task_t *const current_task, command_t *const cmd_checkin) {
    device_recheck_if_due(MAGNETOMETER_ID);
    device_recheck_if_due(GYROSCOPE_ID);

    // No ADCS command runs in this build (a config command could change the sensor maps under test). Uplinked ones
    // still hold a reference to their buffer, which has to be released.
    command_t cmd;
    while (xQueueReceive(p_adcs_task->command_queue, &cmd, 0) == pdPASS) {
        warning("adcs: polarity test build, ignoring ADCS command (operation %d)\n", cmd.operation);
        if (cmd.data_type == CMD_DATA_UPLINK) {
            uplink_cmd_release(&cmd.data.uplink_cmd);
        }
    }

    if (should_checkin(current_task)) {
        while (enqueue_command(cmd_checkin) != SUCCESS) {
            warning("adcs: Failed to enqueue watchdog checkin command\n");
        }
    }
}

// Fixed-rate pacing (vTaskDelayUntil is disabled in the ASF FreeRTOS config). If a step overran, starts again from now.
static void delay_until(TickType_t *const next_wake, const uint32_t period_ms) {
    *next_wake += (TickType_t)((period_ms * configTICK_RATE_HZ) / 1000u);
    const TickType_t now = xTaskGetTickCount();
    const int32_t wait_ticks = (int32_t)(*next_wake - now);
    if (wait_ticks > 0) {
        os_delay_ms((uint32_t)(((uint64_t)wait_ticks * 1000u) / configTICK_RATE_HZ));
    } else {
        *next_wake = now;
    }
}

/* ---------- COIL SEQUENCE ---------- */

    #if defined(POLARITY_COIL_SEQUENCE) || defined(POLARITY_MTQ_TOGGLE)

typedef struct {
    const char *name;
    int8_t sign; // of the duty on POLARITY_AXIS: +1, -1 or 0 (off)
    uint32_t seconds;
} coil_step_t;

        #ifdef POLARITY_MTQ_TOGGLE
static const coil_step_t COIL_STEPS[] = {
    {"ON", 1, POLARITY_MTQ_TOGGLE_S},
    {"OFF", 0, POLARITY_MTQ_TOGGLE_S},
};
        #else
static const coil_step_t COIL_STEPS[] = {
    {"OFF", 0, POLARITY_OFF_S},
    {"POS", 1, POLARITY_ON_S},
    {"OFF", 0, POLARITY_OFF_S},
    {"NEG", -1, POLARITY_ON_S},
};
        #endif
        #define NUM_COIL_STEPS (sizeof(COIL_STEPS) / sizeof(COIL_STEPS[0]))

// In low power idle the coils are held off, as the flight loop does
static void apply_step(const coil_step_t *const step, const bool low_power) {
    if (low_power) {
        mtq_stop_all();
    } else {
        float duty[MTQ_AXIS_COUNT] = {0.0f, 0.0f, 0.0f};
        duty[POLARITY_AXIS] = (float)step->sign * POLARITY_DUTY;
        mtq_set_all(duty[MTQ_X], duty[MTQ_Y], duty[MTQ_Z]);
    }

    // What the driver took, so a clamp or a quiet period (the radio's mtq_quiet_begin()) shows up
    line_t line;
    line_begin(&line, "MTQ", now_ms());
    line_char(&line, ',');
    line_str(&line, low_power ? "LOWPOWER" : step->name);
    line_fixed(&line, mtq_get_duty(MTQ_X), 3);
    line_fixed(&line, mtq_get_duty(MTQ_Y), 3);
    line_fixed(&line, mtq_get_duty(MTQ_Z), 3);
    line_send(&line);
}

static void run_coil_sequence(pvdx_task_t *const current_task, command_t *const cmd_checkin) {
    static const char AXIS_NAMES[MTQ_AXIS_COUNT] = {'X', 'Y', 'Z'};
    line_t line = {.len = 0};
        #ifdef POLARITY_MTQ_TOGGLE
    line_str(&line, "# ADCS magnetorquer test: no sensor reads, axis ");
    line_char(&line, AXIS_NAMES[POLARITY_AXIS]);
    line_str(&line, " at duty");
    line_fixed(&line, POLARITY_DUTY, 3);
    line_str(&line, " (ON/OFF s");
    line_u32(&line, POLARITY_MTQ_TOGGLE_S);
    line_u32(&line, POLARITY_MTQ_TOGGLE_S);
    line_str(&line, "), starting ON");
            #ifdef POLARITY_MTQ_READ_MAG
    line_str(&line, ", built-in magnetometer every ms");
    line_u32(&line, POLARITY_SAMPLE_MS);
            #endif
    line_send(&line);
            #ifdef POLARITY_MTQ_READ_MAG
    send_text("#MAG,t_ms,u8_uT,u9_uT,u10_uT,bx_uT,by_uT,bz_uT,norm_uT");
    send_text("#MAGAVG: the same columns, averaged over the last 1 s");
            #endif
        #else
    line_str(&line, "# ADCS polarity test: coil sequence on axis ");
    line_char(&line, AXIS_NAMES[POLARITY_AXIS]);
    line_str(&line, ", duty");
    line_fixed(&line, POLARITY_DUTY, 3);
    line_str(&line, " (OFF/POS/OFF/NEG s");
    line_u32(&line, POLARITY_OFF_S);
    line_u32(&line, POLARITY_ON_S);
    line_u32(&line, POLARITY_OFF_S);
    line_u32(&line, POLARITY_ON_S);
    line_str(&line, "), sample ms");
    line_u32(&line, POLARITY_SAMPLE_MS);
    line_send(&line);
    send_sensor_headers();
        #endif
    send_text("#MTQ,t_ms,step,duty_x,duty_y,duty_z");
    send_text("#MTQNEXT,t_ms,step,seconds");

        #ifdef POLARITY_READS_MAG
    average_t mag_avg;
    memset(&mag_avg, 0, sizeof(mag_avg));
        #endif
        #ifdef POLARITY_COIL_SEQUENCE
    average_t gyro_avg;
    memset(&gyro_avg, 0, sizeof(gyro_avg));
        #endif

    size_t step_index = 0;
    uint32_t step_samples = 0;
    bool low_power = state_machine_get_current_state() == STATE_LOW_POWER_IDLE;
    apply_step(&COIL_STEPS[step_index], low_power);
    TickType_t next_wake = xTaskGetTickCount();

    while (true) {
        service(current_task, cmd_checkin);

        const bool now_low_power = state_machine_get_current_state() == STATE_LOW_POWER_IDLE;
        if (now_low_power != low_power) {
            low_power = now_low_power;
            warning("adcs: polarity test %s low power idle, coils %s\n", low_power ? "entered" : "left",
                    low_power ? "held off" : "back on the sequence");
            apply_step(&COIL_STEPS[step_index], low_power);
        }

        const uint32_t t_ms = now_ms();
        step_samples++;
        #ifdef POLARITY_COIL_SEQUENCE
        sample_and_send(t_ms, step_samples, &mag_avg, &gyro_avg);
        #elif defined(POLARITY_MTQ_READ_MAG)
        // Built-in magnetometer only (steps are whole seconds, so averaging windows never straddle a change)
        float mag[NUM_COLUMNS];
        sample_mag(mag);
        send_columns("MAG", t_ms, mag, MAG_DECIMALS, MAG_DECIMALS);
        average_add(&mag_avg, mag);
        if (step_samples % POLARITY_AVG_SAMPLES == 0) {
            average_send("MAGAVG", t_ms, &mag_avg, MAG_DECIMALS, MAG_DECIMALS);
        }
        #endif

        // Count down to the next step if it turns a coil on (in the toggle test, to every change)
        const size_t next_index = (step_index + 1) % NUM_COIL_STEPS;
        const uint32_t remaining = COIL_STEPS[step_index].seconds * POLARITY_SAMPLES_PER_S - step_samples;
        #ifdef POLARITY_MTQ_TOGGLE
        const bool announce = true;
        #else
        const bool announce = COIL_STEPS[next_index].sign != 0;
        #endif
        if (!low_power && announce && remaining > 0 && remaining % POLARITY_SAMPLES_PER_S == 0 &&
            remaining / POLARITY_SAMPLES_PER_S <= POLARITY_WARN_S) {
            line_begin(&line, "MTQNEXT", t_ms);
            line_char(&line, ',');
            line_str(&line, COIL_STEPS[next_index].name);
            line_u32(&line, remaining / POLARITY_SAMPLES_PER_S);
            line_send(&line);
        }

        if (remaining == 0) {
            step_index = next_index;
            step_samples = 0;
            apply_step(&COIL_STEPS[step_index], low_power);
        }

        delay_until(&next_wake, POLARITY_SAMPLE_MS);
    }
}

    #endif // POLARITY_COIL_SEQUENCE || POLARITY_MTQ_TOGGLE

/* ---------- SENSORS ONLY ---------- */

    #ifdef POLARITY_SENSORS_ONLY

// The coils stay off: adcs_polarity_test_run() stopped them and nothing here drives them
static void run_sensors_only(pvdx_task_t *const current_task, command_t *const cmd_checkin) {
    line_t line = {.len = 0};
    line_str(&line, "# ADCS polarity test: sensors only, coils off, sample ms");
    line_u32(&line, POLARITY_SAMPLE_MS);
    line_send(&line);
    send_sensor_headers();

    average_t mag_avg;
    average_t gyro_avg;
    memset(&mag_avg, 0, sizeof(mag_avg));
    memset(&gyro_avg, 0, sizeof(gyro_avg));

    uint32_t window_samples = 0;
    TickType_t next_wake = xTaskGetTickCount();
    while (true) {
        service(current_task, cmd_checkin);
        window_samples = window_samples % POLARITY_AVG_SAMPLES + 1;
        sample_and_send(now_ms(), window_samples, &mag_avg, &gyro_avg);
        delay_until(&next_wake, POLARITY_SAMPLE_MS);
    }
}

    #endif // POLARITY_SENSORS_ONLY

/* ---------- GYRO BIAS / NOISE ---------- */

    #ifdef POLARITY_GYRO_BIAS

static void run_gyro_bias(pvdx_task_t *const current_task, command_t *const cmd_checkin) {
    line_t line = {.len = 0};
    line_str(&line, "# ADCS polarity test: gyro bias/noise, coils off, sample ms");
    line_u32(&line, POLARITY_GYRO_SAMPLE_MS);
    line_str(&line, ", seconds");
    line_u32(&line, POLARITY_GYRO_DURATION_S);
    line_send(&line);
    send_text("#GYR,t_ms,gx_dps,gy_dps,gz_dps,wx_dps,wy_dps,wz_dps,temp_C");

    const uint32_t num_samples = POLARITY_GYRO_DURATION_S * (1000u / POLARITY_GYRO_SAMPLE_MS);
    TickType_t next_wake = xTaskGetTickCount();
    for (uint32_t i = 0; i < num_samples; i++) {
        service(current_task, cmd_checkin);
        float gyro[NUM_COLUMNS];
        const uint32_t t_ms = now_ms();
        sample_gyro(gyro);
        send_columns("GYR", t_ms, gyro, GYRO_DECIMALS, TEMP_DECIMALS);
        delay_until(&next_wake, POLARITY_GYRO_SAMPLE_MS);
    }

    line_begin(&line, "# done: gyro bias run finished, samples", now_ms());
    line_u32(&line, num_samples);
    line_send(&line);

    while (true) {
        service(current_task, cmd_checkin);
        os_delay_ms(1000);
    }
}

    #endif // POLARITY_GYRO_BIAS

/* ---------- ENTRY ---------- */

void adcs_polarity_test_run(pvdx_task_t *const current_task) {
    // The coils stay off unless the sequence below turns them on
    mtq_stop_all();

    // The as-built maps (sensor_frames.h), which the test checks; body() never runs, so nothing else changes them
    sensor_maps_reset();

    #ifdef POLARITY_MTQ_TOGGLE
    warning("adcs: ADCS_POLARITY_TEST build (MTQ=): no ADCS control, no sensor reads, one coil toggled on/off\n");
    #elif defined(POLARITY_GYRO_BIAS) || defined(POLARITY_SENSORS_ONLY)
    warning("adcs: ADCS_POLARITY_TEST build: no ADCS control, the coils stay off\n");
    #else
    warning("adcs: ADCS_POLARITY_TEST build: no ADCS control, the coils are driven only by the polarity test\n");
    #endif
    #if POLARITY_QUIET_OTHER_LOGS
    set_log_level(WARNING);
    #endif

    command_t cmd_checkin = get_watchdog_checkin_command(current_task);
    #ifdef POLARITY_GYRO_BIAS
    run_gyro_bias(current_task, &cmd_checkin);
    #elif defined(POLARITY_SENSORS_ONLY)
    run_sensors_only(current_task, &cmd_checkin);
    #else
    run_coil_sequence(current_task, &cmd_checkin);
    #endif
}

#endif // ADCS_POLARITY_TEST
