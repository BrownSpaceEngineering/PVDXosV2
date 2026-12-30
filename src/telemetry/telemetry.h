#ifndef PVDX_TELEMETRY_H
#define PVDX_TELEMETRY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ccsds/spp.h"
#include "drivers/gyro/gyro_driver.h"
#include "drivers/magnetometer/magnetometer_driver.h"
#include "drivers/magnetorquer/magnetorquer_driver.h"
#include "drivers/mram/mram_driver.h"
#include "drivers/photodiode/photodiode_driver.h"
#include "misc/errors/error_log.h"
#include "states.h"

// Reference: PVDX UHF Uplink/Downlink Summary 3/3/2026
// (https://docs.google.com/spreadsheets/d/1XYJBU4V2vjlKj8QtCxaPuW247gf_tx6XY4dey5q0v0k/edit?usp=sharing)
// Every multi-byte value is sent most significant byte first, and floats are sent as their IEEE 754 bits
// The downlink is sent without CFDP: one serialized downlink is the user data of one SPP packet (CCSDS_APID_TELEMETRY),
// which fits in one USLP frame and one AT86 frame (see uhf_beacon_prepare()). The packet's secondary header carries the
// callsign, timestamp and boot timestamp, so the downlink itself doesn't.
// Uplinked commands are parsed in tasks/cfdp/uplink_parse.c

#define TELEMETRY_FALSE 0x00
#define TELEMETRY_TRUE 0x01

/* ---------- DOWNLINK ---------- */

// Size of the whole telemetry space packet, SPP headers included
#define TELEMETRY_PACKET_SIZE 526
// Size of a serialized downlink: the packet's user data. Bytes after the last field are spare, and are sent as zeros
#define TELEMETRY_DOWNLINK_SIZE (TELEMETRY_PACKET_SIZE - SPP_PRIMARY_HEADER_SIZE - SPP_SECONDARY_HEADER_SIZE)

/*
 * Byte layout of a serialized downlink (offsets from the start of the SPP user data; the order of
 * telemetry_downlink_serialize()). Keep this table, the TEL_DOWNLINK_OFF_* macros below, the serializer and the
 * offsets in src/tests/test.c in step whenever a field is added, and tell the ground station team: they decode by offset.
 *
 *   offset  size  section
 *        0     1  Boot: stage2_slot
 *        1     1  Boot: repair
 *        2     8  Boot: blocks_flagged (uint64)
 *       10     8  Boot: blocks_unfixed (uint64)
 *       18     3  sensor status: 2 bits per device (tel_sensor_t)
 *       21    26  magnetometer: revid, bist, raw[3] (int32), gain adjusted[3] (float, uT)
 *       47    12  magnetorquer duty[3] (float, -1..1)
 *       59    36  photodiode raw ADC codes[18] (uint16)
 *       95    24  gyro: raw[3] (int32), rate[3] (float, deg/s)
 *      119     2  camera: last capture succeeded, resolution
 *      121     4  S-band: last transmission timestamp
 *      125    64  EPS: charge, voltage, current, temperature (4 floats each)
 *      189    43  state machine: history[8], transition times[8], input variables[3]
 *      232   113  ADCS (tel_adcs_data_t; its own table is above that struct)
 *      345    64  command timestamps[16]
 *      409    37  MRAM: status, reflash count, reflash timestamps[8]
 *      446    44  OS errors (error_log_t): codes[4], times[4], counts[4] (uint16), total
 *      490    16  thermistor temperatures[4] (float, deg C; NaN for one that failed)
 *
 * The timestamp and boot timestamp are in the SPP secondary header, not here.
 */
#define TEL_DOWNLINK_OFF_SENSOR_STATUS 18
#define TEL_DOWNLINK_OFF_ADCS 232
#define TEL_DOWNLINK_ADCS_SIZE 113
#define TEL_DOWNLINK_OFF_COMMANDS (TEL_DOWNLINK_OFF_ADCS + TEL_DOWNLINK_ADCS_SIZE)      // 345
#define TEL_DOWNLINK_OFF_MRAM (TEL_DOWNLINK_OFF_COMMANDS + 16 * 4)                      // 409
#define TEL_DOWNLINK_OFF_OS_ERRORS (TEL_DOWNLINK_OFF_MRAM + 1 + 4 + 8 * 4)              // 446
#define TEL_DOWNLINK_OFF_THERMISTORS (TEL_DOWNLINK_OFF_OS_ERRORS + ERROR_LOG_LENGTH * 10 + 4) // 490
#define TEL_DOWNLINK_USED_SIZE (TEL_DOWNLINK_OFF_THERMISTORS + 4 * 4)                         // 506
_Static_assert(TEL_DOWNLINK_USED_SIZE <= TELEMETRY_DOWNLINK_SIZE, "the downlink fields don't fit in the downlink");

// Health of a device, sent as 2 bits (see tel_sensor_t)
typedef enum {
    TEL_DEVICE_STATUS_OK = 0,
    TEL_DEVICE_STATUS_DISABLED,
    TEL_DEVICE_STATUS_BROKEN,
} tel_device_status_t;

// Devices whose status is sent. Device n's tel_device_status_t is byte n / 4 of the sensor status section, bits
// 2 * (n % 4) and up, packed like the MRAM status. A device's readings keep their last good values while it isn't OK
typedef enum {
    TEL_SENSOR_GYRO = 0,
    TEL_SENSOR_PHOTODIODES,
    TEL_SENSOR_CAMERA,
    TEL_SENSOR_DISPLAY,
    TEL_SENSOR_UHF,
    TEL_SENSOR_SBAND,
    TEL_SENSOR_BATTERY_1, // the four battery packs' fuel gauges, in order
    TEL_SENSOR_BATTERY_2,
    TEL_SENSOR_BATTERY_3,
    TEL_SENSOR_BATTERY_4,
    TEL_SENSOR_THERMISTOR,
    TEL_SENSOR_COUNT, // not a device; at most 12
} tel_sensor_t;

#define TEL_SENSOR_STATUS_SIZE 3
_Static_assert(TEL_SENSOR_COUNT <= 4 * TEL_SENSOR_STATUS_SIZE, "device statuses must fit in the sensor status section");

typedef struct {
    tel_device_status_t status[TEL_SENSOR_COUNT]; // indexed by tel_sensor_t
} tel_sensor_status_t;

typedef struct {
    uint8_t revid_register; // should not change; tells us whether we can talk to the device at all
    uint8_t bist_register;  // BIST register after the startup self test: bits 4-6 are XOK/YOK/ZOK. 0 if it couldn't run
    int32_t raw_readings[3];
    float gain_adjusted_readings[3]; // what is fed into the ADCS algorithms
} tel_magnetometer_data_t;

typedef struct {
    float duty[3]; // signed PWM duty applied to the x, y, z magnetorquers, from -1.0 to 1.0 (sheet: int32 "current";
                   // the OS commands a duty)
} tel_magnetorquer_data_t;

typedef struct {
    uint16_t raw_readings[PHD_COUNT]; // raw ADC codes, indexed by PHD number. Sheet says 22 but only 18 photodiodes
} tel_photodiode_data_t;

typedef struct {
    int32_t raw_rate[3]; // Rate1 in raw counts (SCH16T_SENSITIVITY_RATE1 per dps). The sheet's 26 bytes match the
                         // magnetometer's, but the gyro has no RevID/BIST registers, so it sends 24
    float rate[3];       // degrees per second. Both keep the last good reading while the gyro isn't OK
} tel_gyro_data_t;

typedef struct {
    bool last_capture_succeeded;
    uint8_t resolution; // an arducam_resolution_t
} tel_camera_data_t;

typedef struct {
    uint32_t last_transmission_timestamp; // last attempted transmission
} tel_sband_data_t;

typedef struct {
    // One entry per fuel gauge
    float charge_percent[4];
    float voltage[4];
    float current[4];
    float temperature[4];
} tel_eps_data_t;

typedef struct {
    uint8_t state_history[8];     // last 8 states
    uint32_t transition_times[8]; // unix timestamps of the last 8 transitions (sheet: float32, which can't hold them)
    uint8_t input_variables[3];   // TEL_INPUT_* bits: bit n is input_variables[n / 8] bit n % 8
} tel_state_machine_data_t;

typedef struct {
    float temps[4];
} tel_thermistor_data_t;

// Bits of tel_state_machine_data_t.input_variables: the boolean state machine inputs (input_t in states.h)
typedef enum {
    TEL_INPUT_IN_SUNLIGHT = 0,
    TEL_INPUT_DETUMBLING,
    TEL_INPUT_IMAGE_READY_TO_DISPLAY,
    TEL_INPUT_DISPLAY_ACTIVE,
    TEL_INPUT_PHOTO_TAKEN_FOR_DOWNLINK,
    TEL_INPUT_ADCS_POINTING,
    TEL_INPUT_ADCS_SENSOR_FAULT,
    TEL_INPUT_PEROVSKITE_READY_FOR_DOWNLINK,
    TEL_INPUT_STUDENT_CAPTURE_OVERRIDE,
    TEL_INPUT_UTC_VALID,
    TEL_INPUT_SBAND_PASS_PENDING,
    TEL_INPUT_UHF_PASS_PENDING,
    TEL_INPUT_SAFE_TO_DISABLE_RADIO,
    TEL_INPUT_COUNT, // not an input; at most 24
} tel_input_bit_t;

// ADCS operating mode, sent as 2 bytes in the SET_ADCS_OP_MODE uplink command and as 1 byte in the downlink
typedef enum {
    TEL_ADCS_OPMODE_POINT = 0,         // point whenever possible, detumble (B-dot) whenever not pointing; the default
    TEL_ADCS_OPMODE_DETUMBLE_ONLY = 1, // B-dot only: body() never hands off to pointing. body() itself, its sensor
                                       // checks, the attitude filter and the telemetry all keep running every step
    TEL_ADCS_OPMODE_COUNT,             // not a mode
} tel_adcs_opmode_t;

// Bits of tel_adcs_data_t.flags
#define TEL_ADCS_FLAG_POINTING (1u << 0)
#define TEL_ADCS_FLAG_ATTITUDE_VALID (1u << 1)
#define TEL_ADCS_FLAG_POSITION_VALID (1u << 2)
#define TEL_ADCS_FLAG_IN_SUNLIGHT (1u << 3)
#define TEL_ADCS_FLAG_TLE_LOADED (1u << 4)
// The clock can be read (utc_get() succeeded). After a reboot that is usually the UTC restored from MRAM, which is
// behind by however long the satellite was off: readable, but NOT trusted for pointing. See TIME_FROM_GROUND
#define TEL_ADCS_FLAG_UTC_VALID (1u << 5)
// The ground has set the clock since this boot (RAM only, so clear after every reboot). body() is only given
// time_valid = TIME_FROM_GROUND && UTC_VALID, so with this clear the ADCS stays in B-dot and can't point:
//   UTC_VALID clear                    no clock at all
//   UTC_VALID set, TIME_FROM_GROUND clear  clock restored from MRAM, not trusted: waiting for a ground packet
//   both set                           time trusted
#define TEL_ADCS_FLAG_TIME_FROM_GROUND (1u << 6)
// B-dot is raising the body rate instead of lowering it (adcs-c body_bdot_spinup_detected(), latched until a coil
// configuration change or reboot): most likely a reversed magnetorquer. The ground fixes it with SET_ADCS_CONFIG
#define TEL_ADCS_FLAG_BDOT_SPINUP (1u << 7)

// Bits of tel_adcs_data_t.flags2
#define TEL_ADCS_FLAG2_MAG_BIAS_APPLIED (1u << 0)    // body() is subtracting mag_bias_nT from the magnetometer readings
#define TEL_ADCS_FLAG2_OVERRIDE_BDOT (1u << 1)       // an ADCS_OVERRIDE B-dot-only override is running
#define TEL_ADCS_FLAG2_OVERRIDE_DIPOLE_OFF (1u << 2) // an ADCS_OVERRIDE magnetorquers-off override is running
#define TEL_ADCS_FLAG2_CONFIG_SAVE_PENDING (1u << 3) // a SET_ADCS_CONFIG is applied but not in MRAM yet (retrying)
// Bits 4-7: free

// Bits of tel_adcs_data_t.coil_config (from body_get_coil_config(); set from the ground, see exec_command_adcs())
#define TEL_ADCS_COIL_ENABLED_X (1u << 0) // bits 0-2: coil x / y / z enabled
#define TEL_ADCS_COIL_ENABLED_Y (1u << 1)
#define TEL_ADCS_COIL_ENABLED_Z (1u << 2)
#define TEL_ADCS_COIL_REVERSED_X (1u << 3) // bits 3-5: coil x / y / z polarity reversed (sign -1)
#define TEL_ADCS_COIL_REVERSED_Y (1u << 4)
#define TEL_ADCS_COIL_REVERSED_Z (1u << 5)
// Bits 6-7: free. As built (and after every body_reset()) this byte is 0x07: all enabled, none reversed

/*
 * ADCS section of the downlink (TEL_DOWNLINK_ADCS_SIZE bytes from TEL_DOWNLINK_OFF_ADCS). Offsets are from the start
 * of the downlink; all of it is big-endian, signed values are two's complement
 *
 *   offset  size  field
 *      232    12  position[3]            float, ECI m
 *      244    12  attitude[3]            float, rotation vector rad
 *      256    12  gyro_bias[3]           float, rad/s
 *      268    24  covariance_diag[6]     float, rad^2 then (rad/s)^2
 *      292     1  opmode
 *      293     1  flags                  TEL_ADCS_FLAG_*
 *      294     2  filter_resets
 *      296     4  tle_epoch_unix_time
 *      300    18  rej_gyro_stuck, rej_gyro_spike, rej_mag_stuck, rej_mag_norm, rej_mag_nan, rej_innovation_gated,
 *                 rej_null_ptr, rej_bad_dt, rej_pd_total   (uint16 each)
 *      318     3  pd_failing_mask        low 24 bits
 *      321     1  tle_accepted
 *      322     1  tle_rejected
 *      323     1  tle_last_reject
 *      324     2  orbit_fail_streak
 *      326     1  orbit_fail_reason
 *      327     2  gyro_fail_streak
 *      329     6  mag_bias_nT[3]         int16, nT
 *      335     1  flags2                 TEL_ADCS_FLAG2_*
 *      336     1  coil_config            TEL_ADCS_COIL_*
 *      337     3  mag_map[3]             int8 sensor axis codes
 *      340     3  gyro_map[3]            int8 sensor axis codes
 *      342     2  rej_mag_gyro_mismatch  uint16
 *    = 344 last byte of the section; 113 bytes in all
 */
typedef struct {
    float position[3];            // ECI, meters, from the last SGP4 propagation; zero if TEL_ADCS_FLAG_POSITION_VALID is clear
    float attitude[3];            // body-to-ECI rotation vector (axis * angle), radians; zero if TEL_ADCS_FLAG_ATTITUDE_VALID is clear
    float gyro_bias[3];           // estimated gyro bias, rad/s, in body axes
    float covariance_diag[6];     // filter covariance diagonal: attitude error variances (rad^2), then gyro bias variances
    uint8_t opmode;               // a tel_adcs_opmode_t
    uint8_t flags;                // TEL_ADCS_FLAG_* bits
    uint16_t filter_resets;       // times the filter has diverged and fallen back to detumbling since boot
    uint32_t tle_epoch_unix_time; // epoch of the TLE in use, truncated to whole seconds; 0 if none is loaded

    // Sensor and input checks in body() (adcs-c body_sensor_rejects_t), compacted. Counters are totals since boot and
    // saturate at their maximum instead of wrapping (a stuck sensor reaches 65535 in under 2 hours at 10 Hz)
    uint16_t rej_gyro_stuck, rej_gyro_spike;           // gyro samples rejected: exact repeats, implausible jumps
    uint16_t rej_mag_stuck, rej_mag_norm, rej_mag_nan; // magnetometer samples rejected: repeats, |B| vs model, NaN
    uint16_t rej_innovation_gated;                     // filter updates skipped by the innovation gate
    uint16_t rej_null_ptr, rej_bad_dt;                 // body() calls with a NULL input / an unusable dt
    uint16_t rej_pd_total;                             // photodiode readings rejected, all diodes together
    uint32_t pd_failing_mask;           // bit k: photodiode k rejected for TEL_ADCS_PD_FAILING_TICKS ticks in a row now. Sent as 3 bytes
    uint8_t tle_accepted, tle_rejected; // TLE uplinks adopted / rejected
    uint8_t tle_last_reject;            // BODY_ORBIT_* reason of the most recent rejected TLE
    uint16_t orbit_fail_streak;         // consecutive ticks with no usable orbit (0 = orbit OK now)
    uint8_t orbit_fail_reason;          // BODY_ORBIT_* reason for that; 0 while OK
    uint16_t gyro_fail_streak;          // consecutive ticks the gyro has been unusable (0 = healthy now)

    // Calibration and ground-set configuration in adcs-c, so the ground can see what is actually in use
    int16_t mag_bias_nT[3]; // on-orbit magnetometer hard-iron estimate (body_get_mag_bias()), nT, saturated at
                            // +-32767 (adcs-c rejects estimates over 10 uT, so it fits). Only subtracted from the
                            // readings while TEL_ADCS_FLAG2_MAG_BIAS_APPLIED is set
    uint8_t flags2;         // TEL_ADCS_FLAG2_* bits
    uint8_t coil_config;    // TEL_ADCS_COIL_* bits (body_get_coil_config())
    // Sensor -> body axis maps (body_get_sensor_maps()): entry i is the sensor axis that body axis i reads,
    // +-1 / +-2 / +-3 = +- sensor x / y / z (see sensor_frames.h in adcs-c)
    int8_t mag_map[3];
    int8_t gyro_map[3];
    // Magnetometer readings that stayed frozen while the gyro saw rotation (adcs-c rejects.mag_gyro_mismatch), total
    uint16_t rej_mag_gyro_mismatch;
} tel_adcs_data_t;

// A photodiode counts as failing in pd_failing_mask after this many consecutive rejected ticks (1 s at 10 Hz), so one
// noisy sample doesn't flag it
#define TEL_ADCS_PD_FAILING_TICKS 10u

typedef struct {
    mram_status_t status;           // 2 bits per MRAM chip (MRAM_STATE_*), packed as by set_mram_state() (sheet: uint8[3])
    uint32_t reflash_count;         // boots on which the bootloader repaired flash from MRAM, kept in MRAM by main.c
    uint32_t reflash_timestamps[8]; // last 8 reflashes, newest first: the last UTC saved before each one's reset
} tel_mram_data_t;

typedef struct {
    uint8_t stage2_slot;     // Stage-2 copy number (1-8), or BOOT_STAGE2_SLOT_*
    uint8_t repair;          // boot_repair_t; BOOT_REPAIR_DONE is 4
    uint64_t blocks_flagged; // Bit n: app block n failed CRC or had a flash ECC error
    uint64_t blocks_unfixed; // Bit n: app block n was still wrong at OS startup
} tel_boot_data_t;

typedef struct {
    tel_boot_data_t boot;
    tel_sensor_status_t sensor_status;
    tel_magnetometer_data_t magnetometer;
    tel_magnetorquer_data_t magnetorquer;
    tel_photodiode_data_t photodiode;
    tel_gyro_data_t gyro;
    tel_camera_data_t camera;
    tel_sband_data_t sband;
    tel_eps_data_t eps;
    tel_state_machine_data_t state_machine;
    tel_adcs_data_t adcs;
    uint32_t command_timestamps[16]; // sent timestamps of received commands (sheet: uint16, which can't hold them)
    tel_mram_data_t mram;
    tel_thermistor_data_t thermistors;
    error_log_t os_errors;
} tel_downlink_t;

/**
 * Serializes a downlink: every field of downlink, in order
 *
 * \param downlink - telemetry to send
 * \param buf - buffer to write into; exactly TELEMETRY_DOWNLINK_SIZE bytes are written on success
 * \param buf_size - size of buf, in bytes
 *
 * \return true on failure (NULL args or buf_size < TELEMETRY_DOWNLINK_SIZE), else false
 */
bool telemetry_downlink_serialize(const tel_downlink_t *downlink, uint8_t *buf, size_t buf_size);

/**
 * Fills in downlink with the current telemetry. The timestamps are added later, in the SPP secondary header
 *
 * \param downlink - telemetry to fill in
 */
void telemetry_collect(tel_downlink_t *downlink);

/**
 * Copies the current boot's stage-2 slot and repair results into the telemetry cache
 *
 * \param boot - fields from a valid boot record
 */
void telemetry_update_boot_data(const tel_boot_data_t *boot);

/**
 * Updates only a device's status inside the telemetry cache, as from its device check or after a failed read. Its other
 * telemetry is kept
 *
 * \param sensor - device to update
 * \param status - status of the device
 */
void telemetry_update_sensor_status(tel_sensor_t sensor, tel_device_status_t status);

/**
 * Updates the magnetometer registers inside the telemetry cache
 *
 * \param revid - revid register
 * \param bist - bist register, as read after the RM3100's built-in self test; 0 if it couldn't run
 */
void telemetry_update_magnetometer_registers(uint8_t revid, uint8_t bist);

/**
 * Updates the magnetometer readings inside the telemetry cache
 *
 * \param raw - raw magnetometer data
 * \param gain_adjusted - gain adjusted magnetometer data
 *
 * Called by adcs_read_magnetometer() after every good read; a failed read keeps the last good values
 */
void telemetry_update_magnetometer_readings(const mag_raw_reading_t *raw, const mag_data_t *gain_adjusted);

/**
 * Updates the magnetorquer data inside the telemetry cache
 *
 * \param mag_data - signed PWM duty of each magnetorquer, from -1.0 to 1.0
 *
 * Called by adcs_publish_telemetry() every ADCS step, with the duty the driver last applied (mtq_get_duty(), after
 * its clamping; 0 while the coils are held off, e.g. in low power idle)
 */
void telemetry_update_magnetorquer_data(const mag_torque_input_t *mag_data);

/**
 * Updates the photodiode data inside the telemetry cache
 *
 * \param photodiode_data - raw ADC codes, as from phd_read_all(), or NULL if the read failed. The last good codes are
 * then kept and the photodiodes are marked as broken
 */
void telemetry_update_photodiode_data(const uint16_t photodiode_data[PHD_COUNT]);

/**
 * Updates the gyroscope data inside the telemetry cache
 *
 * \param gyro_readings - gyroscope data to update, or NULL if the read failed. The last good rates are then kept and
 * the gyroscope is marked as broken
 */
void telemetry_update_gyro_data(const SCH1_result_t *gyro_readings);

/**
 * Updates the camera data inside the telemetry cache from the result of a capture. SUCCESS is a good capture and OK
 * health, ERROR_TASK_DISABLED a failed capture and DISABLED health, and anything else a failed capture and BROKEN health
 *
 * \param capture_result - what camera_capture() returned
 * \param resolution - resolution of the capture, an arducam_resolution_t
 */
void telemetry_update_camera_data(status_t capture_result, uint8_t resolution);

/**
 * Updates the display status inside the telemetry cache
 *
 * \param display_status - status of the display
 */
void telemetry_update_display_data(tel_device_status_t display_status);

/**
 * Updates the display status inside the telemetry cache from the result of a display command. SUCCESS is OK health,
 * ERROR_TASK_DISABLED DISABLED, and anything else BROKEN
 *
 * \param result - what the display command returned
 */
void telemetry_update_display_result(status_t result);

/**
 * Updates the UHF status inside the telemetry cache
 *
 * \param uhf_status - status of the UHF radio
 */
void telemetry_update_uhf_data(tel_device_status_t uhf_status);

/**
 * Updates the sband data inside the telemetry cache
 *
 * \param sband_status - status of the sband
 * \param last_transmission_timestamp - timestamp of last sband transmission
 */
void telemetry_update_sband_data(tel_device_status_t sband_status, uint32_t last_transmission_timestamp);

/**
 * Updates the ADCS data inside the telemetry cache
 *
 * \param adcs_data - ADCS data to update
 *
 * Called by adcs_publish_telemetry() at the end of every ADCS step
 */
void telemetry_update_adcs_data(const tel_adcs_data_t *adcs_data);

/**
 * Updates the eps data inside the telemetry cache from a good read, and marks the pack as OK
 *
 * \param pack_number - battery pack being read, from 0 to 3
 * \param charge_percent - state of charge, in percent
 * \param voltage - total pack voltage, in volts
 * \param current - current, in amps
 * \param temperature - temperature, in degrees Celsius
 */
void telemetry_update_eps_data(uint8_t pack_number, float charge_percent, float voltage, float current, float temperature);

/**
 * Updates the state data inside the telemetry cache
 *
 * \param state - current state
 * \param transition_time - unix time of state transition
 */
void telemetry_update_state(uint8_t state, uint32_t transition_time);

/**
 * Updates the state machine inputs inside the telemetry cache, packed as TEL_INPUT_* bits. Only the boolean inputs are
 * sent; the battery level, times and ticks aren't
 *
 * \param inputs - the state machine's inputs
 */
void telemetry_update_state_inputs(const input_t *inputs);

/**
 * Updates the MRAM chips' status inside the telemetry cache
 *
 * \param status - what mram_map_status() returned
 */
void telemetry_update_mram_status(mram_status_t status);

/**
 * Updates the reflash history inside the telemetry cache
 *
 * \param count - boots on which the bootloader repaired flash from MRAM
 * \param timestamps - unix times of the last 8 of them, newest first
 */
void telemetry_update_reflashes(uint32_t count, const uint32_t timestamps[8]);

/**
 * Adds a received command to the telemetry cache. The oldest of the last 16 commands is dropped
 *
 * \param command_timestamp - sent timestamp of the received command
 */
void telemetry_update_command(uint32_t command_timestamp);

/**
 * Updates the thermistor temperatures inside the telemetry cache
 *
 * \param temps - temperatures from the 4 thermistors, in degrees Celsius (NaN for one that failed), or NULL if the
 * thermistors are disabled. The last temperatures are then kept and the thermistors are marked as broken
 */
void telemetry_update_thermistor_data(const float temps[4]);

#endif
