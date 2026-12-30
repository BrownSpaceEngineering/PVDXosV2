#include "telemetry.h"

#include <math.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#define TEL_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* ---------- WRITING ---------- */

// Writes values into a buffer, big-endian. Once a write doesn't fit, nothing more is written and overflow stays set,
// so a whole sequence of writes can be checked once at the end
typedef struct {
    uint8_t *buf;
    size_t size;
    size_t offset;
    bool overflow;
} tel_writer_t;

/**
 * Reserves n bytes in w
 *
 * \return pointer to the reserved bytes, or NULL if they don't fit
 */
static uint8_t *reserve(tel_writer_t *w, size_t n) {
    if (w->overflow || w->size - w->offset < n) {
        w->overflow = true;
        return NULL;
    }
    uint8_t *p = &w->buf[w->offset];
    w->offset += n;
    return p;
}

static void put_uint8(tel_writer_t *w, uint8_t value) {
    uint8_t *p = reserve(w, 1);
    if (p) {
        p[0] = value;
    }
}

static void put_uint16(tel_writer_t *w, uint16_t value) {
    uint8_t *p = reserve(w, 2);
    if (p) {
        p[0] = (value >> 8) & 0xFF;
        p[1] = value & 0xFF;
    }
}

static void put_uint32(tel_writer_t *w, uint32_t value) {
    uint8_t *p = reserve(w, 4);
    if (p) {
        p[0] = (value >> 24) & 0xFF;
        p[1] = (value >> 16) & 0xFF;
        p[2] = (value >> 8) & 0xFF;
        p[3] = value & 0xFF;
    }
}

static void put_uint64(tel_writer_t *w, uint64_t value) {
    put_uint32(w, (uint32_t)(value >> 32));
    put_uint32(w, (uint32_t)value);
}

static void put_float(tel_writer_t *w, float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    put_uint32(w, bits);
}

static void put_bytes(tel_writer_t *w, const void *src, size_t n) {
    uint8_t *p = reserve(w, n);
    if (p) {
        memcpy(p, src, n);
    }
}

static void put_floats(tel_writer_t *w, const float *values, size_t n) {
    for (size_t i = 0; i < n; i++) {
        put_float(w, values[i]);
    }
}

static void put_uint16s(tel_writer_t *w, const uint16_t *values, size_t n) {
    for (size_t i = 0; i < n; i++) {
        put_uint16(w, values[i]);
    }
}

static void put_int32s(tel_writer_t *w, const int32_t *values, size_t n) {
    for (size_t i = 0; i < n; i++) {
        put_uint32(w, (uint32_t)values[i]);
    }
}

static void put_uint32s(tel_writer_t *w, const uint32_t *values, size_t n) {
    for (size_t i = 0; i < n; i++) {
        put_uint32(w, values[i]);
    }
}

// Booleans are sent as TELEMETRY_TRUE or TELEMETRY_FALSE rather than whatever nonzero value they hold
static void put_bool(tel_writer_t *w, bool value) {
    put_uint8(w, value ? TELEMETRY_TRUE : TELEMETRY_FALSE);
}

/* ---------- DOWNLINK ---------- */
// Telemetry downlink cache - starts health as disabled before the devices check in
static tel_downlink_t tel_cache = {.sensor_status.status = {[0 ... TEL_SENSOR_COUNT - 1] = TEL_DEVICE_STATUS_DISABLED}};

static void serialize_boot(tel_writer_t *w, const tel_boot_data_t *boot) {
    put_uint8(w, boot->stage2_slot);
    put_uint8(w, boot->repair);
    put_uint64(w, boot->blocks_flagged);
    put_uint64(w, boot->blocks_unfixed);
}

static void serialize_sensor_status(tel_writer_t *w, const tel_sensor_status_t *sensors) {
    uint8_t packed[TEL_SENSOR_STATUS_SIZE] = {0};
    for (size_t i = 0; i < TEL_SENSOR_COUNT; i++) {
        packed[i / 4] |= (uint8_t)(((uint8_t)sensors->status[i] & 0x03u) << (2 * (i % 4)));
    }
    put_bytes(w, packed, sizeof(packed));
}

static void serialize_magnetometer(tel_writer_t *w, const tel_magnetometer_data_t *mag) {
    put_uint8(w, mag->revid_register);
    put_uint8(w, mag->bist_register);
    put_int32s(w, mag->raw_readings, TEL_ARRAY_LEN(mag->raw_readings));
    put_floats(w, mag->gain_adjusted_readings, TEL_ARRAY_LEN(mag->gain_adjusted_readings));
}

static void serialize_gyro(tel_writer_t *w, const tel_gyro_data_t *gyro) {
    put_int32s(w, gyro->raw_rate, TEL_ARRAY_LEN(gyro->raw_rate));
    put_floats(w, gyro->rate, TEL_ARRAY_LEN(gyro->rate));
}

static void serialize_eps(tel_writer_t *w, const tel_eps_data_t *eps) {
    put_floats(w, eps->charge_percent, TEL_ARRAY_LEN(eps->charge_percent));
    put_floats(w, eps->voltage, TEL_ARRAY_LEN(eps->voltage));
    put_floats(w, eps->current, TEL_ARRAY_LEN(eps->current));
    put_floats(w, eps->temperature, TEL_ARRAY_LEN(eps->temperature));
}

static void serialize_state_machine(tel_writer_t *w, const tel_state_machine_data_t *sm) {
    put_bytes(w, sm->state_history, sizeof(sm->state_history));
    put_uint32s(w, sm->transition_times, TEL_ARRAY_LEN(sm->transition_times));
    put_bytes(w, sm->input_variables, sizeof(sm->input_variables));
}

static void serialize_adcs(tel_writer_t *w, const tel_adcs_data_t *adcs) {
    put_floats(w, adcs->position, TEL_ARRAY_LEN(adcs->position));
    put_floats(w, adcs->attitude, TEL_ARRAY_LEN(adcs->attitude));
    put_floats(w, adcs->gyro_bias, TEL_ARRAY_LEN(adcs->gyro_bias));
    put_floats(w, adcs->covariance_diag, TEL_ARRAY_LEN(adcs->covariance_diag));
    put_uint8(w, adcs->opmode);
    put_uint8(w, adcs->flags);
    put_uint16(w, adcs->filter_resets);
    put_uint32(w, adcs->tle_epoch_unix_time);
    put_uint16(w, adcs->rej_gyro_stuck);
    put_uint16(w, adcs->rej_gyro_spike);
    put_uint16(w, adcs->rej_mag_stuck);
    put_uint16(w, adcs->rej_mag_norm);
    put_uint16(w, adcs->rej_mag_nan);
    put_uint16(w, adcs->rej_innovation_gated);
    put_uint16(w, adcs->rej_null_ptr);
    put_uint16(w, adcs->rej_bad_dt);
    put_uint16(w, adcs->rej_pd_total);
    // 18 photodiodes fit in 24 bits: the low 3 bytes of the mask, most significant first
    put_uint8(w, (uint8_t)((adcs->pd_failing_mask >> 16) & 0xFF));
    put_uint8(w, (uint8_t)((adcs->pd_failing_mask >> 8) & 0xFF));
    put_uint8(w, (uint8_t)(adcs->pd_failing_mask & 0xFF));
    put_uint8(w, adcs->tle_accepted);
    put_uint8(w, adcs->tle_rejected);
    put_uint8(w, adcs->tle_last_reject);
    put_uint16(w, adcs->orbit_fail_streak);
    put_uint8(w, adcs->orbit_fail_reason);
    put_uint16(w, adcs->gyro_fail_streak);
    for (size_t i = 0; i < TEL_ARRAY_LEN(adcs->mag_bias_nT); i++) {
        put_uint16(w, (uint16_t)adcs->mag_bias_nT[i]); // two's complement
    }
    put_uint8(w, adcs->flags2);
    put_uint8(w, adcs->coil_config);
    put_bytes(w, adcs->mag_map, sizeof(adcs->mag_map)); // int8: two's complement, one byte each
    put_bytes(w, adcs->gyro_map, sizeof(adcs->gyro_map));
    put_uint16(w, adcs->rej_mag_gyro_mismatch);
}

static void serialize_mram(tel_writer_t *w, const tel_mram_data_t *mram) {
    put_uint8(w, mram->status);
    put_uint32(w, mram->reflash_count);
    put_uint32s(w, mram->reflash_timestamps, TEL_ARRAY_LEN(mram->reflash_timestamps));
}

static void serialize_os_errors(tel_writer_t *w, const error_log_t *os) {
    put_uint32s(w, os->codes, TEL_ARRAY_LEN(os->codes));
    put_uint32s(w, os->times, TEL_ARRAY_LEN(os->times));
    put_uint16s(w, os->counts, TEL_ARRAY_LEN(os->counts));
    put_uint32(w, os->total);
}

void telemetry_collect(tel_downlink_t *downlink) {
    taskENTER_CRITICAL();
    *downlink = tel_cache;
    taskEXIT_CRITICAL();
    error_log_snapshot(&downlink->os_errors);
}

void telemetry_update_boot_data(const tel_boot_data_t *boot) {
    taskENTER_CRITICAL();
    tel_cache.boot = *boot;
    taskEXIT_CRITICAL();
}

void telemetry_update_sensor_status(tel_sensor_t sensor, tel_device_status_t status) {
    if (sensor < TEL_SENSOR_COUNT) {
        taskENTER_CRITICAL();
        tel_cache.sensor_status.status[sensor] = status;
        taskEXIT_CRITICAL();
    }
}

void telemetry_update_magnetometer_registers(uint8_t revid, uint8_t bist) {
    taskENTER_CRITICAL();
    tel_cache.magnetometer.revid_register = revid;
    tel_cache.magnetometer.bist_register = bist;
    taskEXIT_CRITICAL();
}

void telemetry_update_magnetometer_readings(const mag_raw_reading_t *raw, const mag_data_t *gain_adjusted) {
    taskENTER_CRITICAL();
    tel_cache.magnetometer.raw_readings[0] = raw->x;
    tel_cache.magnetometer.raw_readings[1] = raw->y;
    tel_cache.magnetometer.raw_readings[2] = raw->z;
    tel_cache.magnetometer.gain_adjusted_readings[0] = gain_adjusted->x;
    tel_cache.magnetometer.gain_adjusted_readings[1] = gain_adjusted->y;
    tel_cache.magnetometer.gain_adjusted_readings[2] = gain_adjusted->z;
    taskEXIT_CRITICAL();
}

void telemetry_update_magnetorquer_data(const mag_torque_input_t *mag_data) {
    taskENTER_CRITICAL();
    tel_cache.magnetorquer.duty[0] = mag_data->x;
    tel_cache.magnetorquer.duty[1] = mag_data->y;
    tel_cache.magnetorquer.duty[2] = mag_data->z;
    taskEXIT_CRITICAL();
}

void telemetry_update_photodiode_data(const uint16_t photodiode_data[PHD_COUNT]) {
    taskENTER_CRITICAL();
    if (photodiode_data == NULL) {
        tel_cache.sensor_status.status[TEL_SENSOR_PHOTODIODES] = TEL_DEVICE_STATUS_BROKEN;
    } else {
        memcpy(tel_cache.photodiode.raw_readings, photodiode_data, sizeof(tel_cache.photodiode.raw_readings));
        tel_cache.sensor_status.status[TEL_SENSOR_PHOTODIODES] = TEL_DEVICE_STATUS_OK;
    }
    taskEXIT_CRITICAL();
}

void telemetry_update_gyro_data(const SCH1_result_t *gyro_readings) {
    taskENTER_CRITICAL();
    if (gyro_readings == NULL) {
        tel_cache.sensor_status.status[TEL_SENSOR_GYRO] = TEL_DEVICE_STATUS_BROKEN;
    } else {
        for (size_t i = 0; i < 3; i++) {
            tel_cache.gyro.rate[i] = gyro_readings->Rate1[i];
            // gyro_read() gives Rate1 as raw counts / SCH16T_SENSITIVITY_RATE1. The counts are at most 20 bits, so the
            // float rounding error is well under half a count and rounding gets them back exactly
            tel_cache.gyro.raw_rate[i] = (int32_t)lroundf(gyro_readings->Rate1[i] * (float)SCH16T_SENSITIVITY_RATE1);
        }
        tel_cache.sensor_status.status[TEL_SENSOR_GYRO] = TEL_DEVICE_STATUS_OK;
    }
    taskEXIT_CRITICAL();
}

// A device's health from what an operation on it returned: SUCCESS is OK, ERROR_TASK_DISABLED (its task was stopped)
// is DISABLED, and anything else is BROKEN
static tel_device_status_t health_from_result(status_t result) {
    if (result == SUCCESS) {
        return TEL_DEVICE_STATUS_OK;
    }
    if (result == ERROR_TASK_DISABLED) {
        return TEL_DEVICE_STATUS_DISABLED;
    }
    return TEL_DEVICE_STATUS_BROKEN;
}

void telemetry_update_camera_data(status_t capture_result, uint8_t resolution) {
    const tel_device_status_t health = health_from_result(capture_result);

    taskENTER_CRITICAL();
    tel_cache.sensor_status.status[TEL_SENSOR_CAMERA] = health;
    tel_cache.camera.last_capture_succeeded = capture_result == SUCCESS;
    tel_cache.camera.resolution = resolution;
    taskEXIT_CRITICAL();
}

void telemetry_update_display_data(tel_device_status_t display_status) {
    telemetry_update_sensor_status(TEL_SENSOR_DISPLAY, display_status);
}

void telemetry_update_display_result(status_t result) {
    telemetry_update_display_data(health_from_result(result));
}

void telemetry_update_uhf_data(tel_device_status_t uhf_status) {
    telemetry_update_sensor_status(TEL_SENSOR_UHF, uhf_status);
}

void telemetry_update_sband_data(tel_device_status_t sband_status, uint32_t last_transmission_timestamp) {
    taskENTER_CRITICAL();
    tel_cache.sensor_status.status[TEL_SENSOR_SBAND] = sband_status;
    tel_cache.sband.last_transmission_timestamp = last_transmission_timestamp;
    taskEXIT_CRITICAL();
}

void telemetry_update_thermistor_data(const float temps[4]) {
    taskENTER_CRITICAL();
    if (temps == NULL) {
        tel_cache.sensor_status.status[TEL_SENSOR_THERMISTOR] = TEL_DEVICE_STATUS_BROKEN;
    } else {
        memcpy(tel_cache.thermistors.temps, temps, sizeof(tel_cache.thermistors.temps));
        tel_cache.sensor_status.status[TEL_SENSOR_THERMISTOR] = TEL_DEVICE_STATUS_OK;
    }
    taskEXIT_CRITICAL();
}

void telemetry_update_adcs_data(const tel_adcs_data_t *adcs_data) {
    taskENTER_CRITICAL();
    tel_cache.adcs = *adcs_data;
    taskEXIT_CRITICAL();
}

void telemetry_update_eps_data(uint8_t pack_number, float charge_percent, float voltage, float current, float temperature) {
    // 4 battery packs
    if (pack_number < 4) {
        taskENTER_CRITICAL();
        tel_cache.eps.charge_percent[pack_number] = charge_percent;
        tel_cache.eps.voltage[pack_number] = voltage;
        tel_cache.eps.current[pack_number] = current;
        tel_cache.eps.temperature[pack_number] = temperature;
        tel_cache.sensor_status.status[TEL_SENSOR_BATTERY_1 + pack_number] = TEL_DEVICE_STATUS_OK;
        taskEXIT_CRITICAL();
    }
}

void telemetry_update_state(uint8_t state, uint32_t transition_time) {
    tel_state_machine_data_t *sm = &tel_cache.state_machine;

    taskENTER_CRITICAL();
    for (size_t i = 7; i > 0; i--) {
        sm->state_history[i] = sm->state_history[i - 1];
        sm->transition_times[i] = sm->transition_times[i - 1];
    }

    sm->state_history[0] = state;
    sm->transition_times[0] = transition_time;
    taskEXIT_CRITICAL();
}

_Static_assert(TEL_INPUT_COUNT <= 8 * sizeof(((tel_state_machine_data_t *)0)->input_variables), "inputs must fit in input_variables");

// TODO: downlink inputs->power_state_override (AUTO / FORCE_LOW / FORCE_HIGH, 2 bits) so the ground can confirm a PUSP or
// SET_PWR_MODE override took effect. It isn't a bool, so it doesn't fit tel_input_bit_t as is; needs a telemetry sheet change
void telemetry_update_state_inputs(const input_t *inputs) {
    const bool bits[TEL_INPUT_COUNT] = {
        [TEL_INPUT_IN_SUNLIGHT] = inputs->in_sunlight,
        [TEL_INPUT_DETUMBLING] = false, // input_t no longer has detumbling; bit kept so the downlink layout is unchanged
        [TEL_INPUT_IMAGE_READY_TO_DISPLAY] = inputs->image_ready_to_display,
        [TEL_INPUT_DISPLAY_ACTIVE] = inputs->display_active,
        [TEL_INPUT_PHOTO_TAKEN_FOR_DOWNLINK] = inputs->photo_taken_for_downlink,
        [TEL_INPUT_ADCS_POINTING] = inputs->adcs_pointing,
        [TEL_INPUT_ADCS_SENSOR_FAULT] = inputs->adcs_sensor_fault,
        [TEL_INPUT_PEROVSKITE_READY_FOR_DOWNLINK] = inputs->perovskite_data_ready_for_downlink,
        [TEL_INPUT_STUDENT_CAPTURE_OVERRIDE] = inputs->override_take_photo,
        [TEL_INPUT_UTC_VALID] = inputs->utc_valid,
        [TEL_INPUT_SBAND_PASS_PENDING] = inputs->sband_pass_pending,
        [TEL_INPUT_UHF_PASS_PENDING] = inputs->uhf_pass_pending,
        [TEL_INPUT_SAFE_TO_DISABLE_RADIO] = inputs->safe_to_disable_radio,
    };
    uint8_t packed[sizeof(tel_cache.state_machine.input_variables)] = {0};
    for (size_t i = 0; i < TEL_INPUT_COUNT; i++) {
        if (bits[i]) {
            packed[i / 8] |= (uint8_t)(1u << (i % 8));
        }
    }

    taskENTER_CRITICAL();
    memcpy(tel_cache.state_machine.input_variables, packed, sizeof(packed));
    taskEXIT_CRITICAL();
}

void telemetry_update_mram_status(mram_status_t status) {
    taskENTER_CRITICAL();
    tel_cache.mram.status = status;
    taskEXIT_CRITICAL();
}

void telemetry_update_reflashes(uint32_t count, const uint32_t timestamps[8]) {
    taskENTER_CRITICAL();
    tel_cache.mram.reflash_count = count;
    memcpy(tel_cache.mram.reflash_timestamps, timestamps, sizeof(tel_cache.mram.reflash_timestamps));
    taskEXIT_CRITICAL();
}

void telemetry_update_command(uint32_t command_timestamp) {
    taskENTER_CRITICAL();
    for (size_t i = 15; i > 0; i--) {
        tel_cache.command_timestamps[i] = tel_cache.command_timestamps[i - 1];
    }

    tel_cache.command_timestamps[0] = command_timestamp;
    taskEXIT_CRITICAL();
}

bool telemetry_downlink_serialize(const tel_downlink_t *downlink, uint8_t *buf, size_t buf_size) {
    if (downlink == NULL || buf == NULL || buf_size < TELEMETRY_DOWNLINK_SIZE) {
        return true;
    }

    // Only ever write TELEMETRY_DOWNLINK_SIZE bytes, even if buf is bigger
    tel_writer_t w = {.buf = buf, .size = TELEMETRY_DOWNLINK_SIZE};

    // No SPP headers or timestamps here: uhf_beacon_prepare() wraps this in an SPP packet, whose secondary header has them
    serialize_boot(&w, &downlink->boot);
    serialize_sensor_status(&w, &downlink->sensor_status);
    serialize_magnetometer(&w, &downlink->magnetometer);
    put_floats(&w, downlink->magnetorquer.duty, TEL_ARRAY_LEN(downlink->magnetorquer.duty));
    put_uint16s(&w, downlink->photodiode.raw_readings, TEL_ARRAY_LEN(downlink->photodiode.raw_readings));
    serialize_gyro(&w, &downlink->gyro);
    put_bool(&w, downlink->camera.last_capture_succeeded);
    put_uint8(&w, downlink->camera.resolution);
    put_uint32(&w, downlink->sband.last_transmission_timestamp);
    serialize_eps(&w, &downlink->eps);
    serialize_state_machine(&w, &downlink->state_machine);
    const size_t adcs_start = w.offset;
    serialize_adcs(&w, &downlink->adcs);
    // The layout table in telemetry.h is what the ground decodes by: a section that no longer matches it is a bug
    if (adcs_start != TEL_DOWNLINK_OFF_ADCS || w.offset - adcs_start != TEL_DOWNLINK_ADCS_SIZE) {
        return true;
    }
    put_uint32s(&w, downlink->command_timestamps, TEL_ARRAY_LEN(downlink->command_timestamps));
    serialize_mram(&w, &downlink->mram);
    serialize_os_errors(&w, &downlink->os_errors);
    put_floats(&w, downlink->thermistors.temps, TEL_ARRAY_LEN(downlink->thermistors.temps));

    if (w.overflow || w.offset != TEL_DOWNLINK_USED_SIZE) {
        return true; // the fields don't fit in TELEMETRY_DOWNLINK_SIZE, or don't match the layout table in telemetry.h
    }

    // Spare space at the end of the packet
    memset(&buf[w.offset], 0, TELEMETRY_DOWNLINK_SIZE - w.offset);
    return false;
}
