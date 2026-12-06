#ifndef UPLINK_PARSE_H
#define UPLINK_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// An uplink is a file received with CFDP (so it has no SPP headers): a 16-byte preamble followed by n_cmds commands
//   preamble: callsign (6) | message_size (4) | n_cmds (2) | timestamp (4)
//   command:  type (2) | data size (4) | data (data size)
// message_size is the number of bytes after the preamble. Every multi-byte value is sent most significant byte
// first, and floats are sent as their IEEE 754 bits. The format is the "Uplink Command Format (Finalized)" sheet of
// the PVDX UHF Uplink/Downlink Summary.

#define UPLINK_PREAMBLE_SIZE 16
#define UPLINK_CMD_HEADER_SIZE 6
#define UPLINK_CALLSIGN_LENGTH 6
#define UPLINK_CALLSIGN "PVDXGS" // TODO: replace with actual callsign.

#define UPLINK_MAX_CMDS 16
#define UPLINK_DISPLAY_BITMAP_SIZE 8192 // 256 x 64 pixels, 4 bits (16 levels) each
#define UPLINK_KEPLER_COEFFICIENTS 6

// Command types, in the order of the sheet's "PVDX Uplink Commands" table. "Handling" is the sheet's column: Direct
// commands are run from their data as is, MRAM ones have their data kept in MRAM
// TODO: the sheet doesn't number the commands; these values assume they're numbered in table order from 0
typedef enum uplink_cmd_type {
    ENABLE_DISABLE_DEVICE = 0, // device (u16 device_id_t) | state (u8, 1 = enabled, 0 = disabled). Direct
    UPDATE_DISPLAY,            // bitmap (u8[UPLINK_DISPLAY_BITMAP_SIZE]). MRAM
    TAKE_IV_CURVE,             // sampling resolution (u32). Direct
    SEND_IV_CURVE,             // u8, no meaning (the sheet gives its data as N/A). Direct
    TRANSMIT_ON_OFF,           // u8, meaning not given (the sheet gives its data as N/A). Direct
    REBOOT,                    // flag to reboot (u8). TODO: the sheet doesn't give its handling
    TAKE_PHOTO,                // timestamp to take the picture at (u32). MRAM
    SEND_PHOTO,                // number of pictures to send (i32). Direct
    SET_KEPLER_COEFF,          // Kepler coefficients (f32[UPLINK_KEPLER_COEFFICIENTS]). MRAM
    SET_UNIX_TIME,             // Unix time in seconds (u32). Direct
    SET_ADCS_OP_MODE,          // tel_adcs_opmode_t (u16); other values reject the uplink. TODO: the sheet doesn't give its handling
    ADCS_UPDATE_PARAMS,        // uplink_adcs_parameters_t. MRAM
    SET_PWR_MODE,              // power mode (u16 enum). Direct. TODO: the power mode values aren't defined yet
    // Not on the sheet yet (proposed by ADCS; the ground software must use the same numbers): see the structs below
    SET_ADCS_CONFIG,           // uplink_adcs_config_t (UPLINK_ADCS_CONFIG_SIZE bytes). Saved to MRAM by ADCS
    ADCS_OVERRIDE,             // uplink_adcs_override_t (UPLINK_ADCS_OVERRIDE_SIZE bytes). RAM only
    UPLINK_CMD_COUNT,          // not a command
} uplink_cmd_type_e;

typedef uint16_t uplink_cmd_type_t;

// Data for ADCS_UPDATE_PARAMS: a TLE's mean elements, in TLE line 2 order, plus its epoch and B*.
// These are SGP4 mean elements: they must be copied from a TLE as is, not replaced with osculating Kepler elements.
// TODO: the ADCS command format is still being decided. The sheet adds fields after B* that aren't parsed yet: device
// rotation matrices for the magnetometer and magnetorquer (int8_t[3]), flip magnetorquer current (3 bits), a B-dot
// override ("for 1(?) hour, run B-dot only", 1 bit) and a dipole command ("turn off magnetorquers for 1(?) hour",
// 1 bit). Its total of 36 bytes only covers the fields below
typedef struct {
    double epoch_jd;           // TLE epoch, UTC, as a Julian date (a float32 or whole seconds would lose ~km of position)
    float inclination;         // degrees
    float raan;                // degrees, right ascension of the ascending node
    float eccentricity;        // unitless, 0-1
    float argument_of_perigee; // degrees
    float mean_anomaly;        // degrees
    float mean_motion;         // revolutions per day
    float bstar;               // B* drag term, 1/earth radii
} uplink_adcs_parameters_t;

// SET_ADCS_CONFIG: replace the magnetometer / gyro axis maps and / or the magnetorquer configuration, e.g. after a
// sensor or coil is found mounted or wired the wrong way. Only the parts selected in `apply` change. To go back to the
// as-built configuration, send the as-built values (the beacon's mag_map, gyro_map and coil_config show what is in use).
// Wire format (big-endian, 8 bytes): u8 apply | i8[3] mag_map | i8[3] gyro_map | u8 coil_config
#define UPLINK_ADCS_CONFIG_SIZE 8
#define UPLINK_ADCS_CONFIG_MAG_MAP (1u << 0)  // apply mag_map
#define UPLINK_ADCS_CONFIG_GYRO_MAP (1u << 1) // apply gyro_map
#define UPLINK_ADCS_CONFIG_COIL (1u << 2)     // apply coil_config
#define UPLINK_ADCS_CONFIG_APPLY_MASK 0x07u   // any other bit set rejects the uplink
#define UPLINK_ADCS_COIL_CONFIG_MASK 0x3Fu    // TEL_ADCS_COIL_* bits; any other bit set rejects the uplink
typedef struct {
    uint8_t apply;       // UPLINK_ADCS_CONFIG_* bits, at least one
    int8_t mag_map[3];   // per body axis: +-1 / +-2 / +-3 = +- sensor x / y / z (as body_set_sensor_maps())
    int8_t gyro_map[3];  // same codes; must be a proper rotation (checked by body_set_sensor_maps())
    uint8_t coil_config; // TEL_ADCS_COIL_* bits: 0-2 coil x / y / z enabled, 3-5 coil x / y / z reversed
} uplink_adcs_config_t;

// ADCS_OVERRIDE: for a set time, run B-dot only, or keep the magnetorquers off, then go back to the commanded mode.
// Not saved: a reboot ends it, which is the safe default. Timed by the OS tick, so a clock change can't extend it.
// Wire format (big-endian, 3 bytes): u8 kind | u16 minutes
#define UPLINK_ADCS_OVERRIDE_SIZE 3
#define UPLINK_ADCS_OVERRIDE_MAX_MINUTES 1440u // 24 h
typedef enum {
    UPLINK_ADCS_OVERRIDE_CANCEL = 0,     // end an override now (minutes must be 0)
    UPLINK_ADCS_OVERRIDE_BDOT = 1,       // B-dot only (body() keeps estimating, never hands off to pointing)
    UPLINK_ADCS_OVERRIDE_DIPOLE_OFF = 2, // magnetorquers off (body() keeps running, its currents aren't driven)
    UPLINK_ADCS_OVERRIDE_KIND_COUNT,
} uplink_adcs_override_kind_t;
typedef struct {
    uint8_t kind;     // uplink_adcs_override_kind_t
    uint16_t minutes; // 1-UPLINK_ADCS_OVERRIDE_MAX_MINUTES (0 for CANCEL)
} uplink_adcs_override_t;

typedef struct {
    uplink_cmd_type_t type;
    uint32_t data_size;  // bytes of command data
    const uint8_t *data; // raw command data; points into the parsed buffer
    // Command data decoded according to type. UPDATE_DISPLAY and SEND_IV_CURVE have no member here
    union {
        struct {
            uint16_t device; // a device_id_t
            uint8_t enabled; // 1 = enabled, 0 = disabled
        } device_state;      // ENABLE_DISABLE_DEVICE
        uint32_t iv_sampling_resolution;
        uint8_t transmit; // TRANSMIT_ON_OFF; meaning not given yet
        uint8_t reboot;
        uint32_t photo_timestamp;
        int32_t photo_count;
        float kepler_coefficients[UPLINK_KEPLER_COEFFICIENTS];
        uint32_t unix_time;
        uint16_t adcs_op_mode; // a tel_adcs_opmode_t
        uplink_adcs_parameters_t adcs_parameters;
        uint16_t power_mode;
        uplink_adcs_config_t adcs_config;
        uplink_adcs_override_t adcs_override;
    } args;
} uplink_parsed_cmd_t;

typedef struct {
    char callsign[UPLINK_CALLSIGN_LENGTH]; // not NULL-terminated
    uint32_t message_size;                 // bytes after the preamble
    uint16_t n_cmds;
    uint32_t timestamp; // when the uplink was sent
    uplink_parsed_cmd_t cmds[UPLINK_MAX_CMDS];
} uplink_packet_t;

/**
 * Parses and validates a whole uplink, so that nothing in it is run unless all of it is good
 *
 * - No copy (on success, each command's data points into buf, so buf must outlive packet)
 * - Bytes in buf past the end given by message_size are ignored
 * - Rejects the uplink if the callsign isn't UPLINK_CALLSIGN, if message_size runs past len, if there are more
 *   than UPLINK_MAX_CMDS commands, if a command is unknown, has the wrong data size for its type or has invalid
 *   data, or if the commands don't exactly fill message_size
 *
 * \param packet - uplink to fill in; left unspecified on failure
 * \param buf - pointer to start of the uplink
 * \param len - length, in bytes, of buf
 *
 * \return true on failure (malformed or unsupported), else false
 */
bool uplink_packet_parse(uplink_packet_t *packet, const uint8_t *buf, size_t len);

// Data size of an ADCS_UPDATE_PARAMS command (the fields of uplink_adcs_parameters_t on the wire)
#define UPLINK_ADCS_PARAMETERS_SIZE (8 + 4 * 7)

/**
 * Decodes the data of an ADCS_UPDATE_PARAMS command (big-endian, UPLINK_ADCS_PARAMETERS_SIZE bytes). This is the only
 * place that knows its byte layout: uplink_packet_parse() uses it, and so does the ADCS task when it runs the command
 * from the uplink buffer it holds a reference to.
 *
 * \param data - the command's data (uplink_parsed_cmd_t.data); must be UPLINK_ADCS_PARAMETERS_SIZE bytes
 * \param out - decoded parameters
 */
void uplink_decode_adcs_parameters(const uint8_t *data, uplink_adcs_parameters_t *out);

// Decode the data of a SET_ADCS_CONFIG / ADCS_OVERRIDE command (the only places that know their byte layouts; the
// ADCS task uses them on the uplink buffer). No validation here: uplink_packet_parse() already checked the uplink.
void uplink_decode_adcs_config(const uint8_t *data, uplink_adcs_config_t *out);
void uplink_decode_adcs_override(const uint8_t *data, uplink_adcs_override_t *out);

#endif // UPLINK_PARSE_H
