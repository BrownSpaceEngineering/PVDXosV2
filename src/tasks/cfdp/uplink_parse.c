#include "uplink_parse.h"

#include <string.h>

#include "globals.h"
#include "telemetry/telemetry.h"

_Static_assert(sizeof(UPLINK_CALLSIGN) - 1 == UPLINK_CALLSIGN_LENGTH, "UPLINK_CALLSIGN must be UPLINK_CALLSIGN_LENGTH chars");

// Expected command data size, in bytes, for each command type (the "Size" column of the uplink sheet)
static const uint32_t command_data_sizes[UPLINK_CMD_COUNT] = {
    [ENABLE_DISABLE_DEVICE] = 3,
    [UPDATE_DISPLAY] = UPLINK_DISPLAY_BITMAP_SIZE,
    [TAKE_IV_CURVE] = 4,
    [SEND_IV_CURVE] = 1,
    [TRANSMIT_ON_OFF] = 1,
    [REBOOT] = 1,
    [TAKE_PHOTO] = 4,
    [SEND_PHOTO] = 4,
    [SET_KEPLER_COEFF] = 4 * UPLINK_KEPLER_COEFFICIENTS,
    [SET_UNIX_TIME] = 4,
    [SET_ADCS_OP_MODE] = 2,
    [ADCS_UPDATE_PARAMS] = UPLINK_ADCS_PARAMETERS_SIZE,
    [SET_PWR_MODE] = 2,
    [SET_ADCS_CONFIG] = UPLINK_ADCS_CONFIG_SIZE,
    [ADCS_OVERRIDE] = UPLINK_ADCS_OVERRIDE_SIZE,
};

/* ---------- READING ---------- */

// Reads values out of a buffer, big-endian. Once a read doesn't fit, every read returns 0 and overflow stays set,
// so a whole sequence of reads can be checked once at the end
typedef struct {
    const uint8_t *buf;
    size_t size;
    size_t offset;
    bool overflow;
} uplink_reader_t;

/**
 * Consumes n bytes from r
 *
 * \return pointer to the consumed bytes, or NULL if there aren't n left
 */
static const uint8_t *consume(uplink_reader_t *r, size_t n) {
    if (r->overflow || r->size - r->offset < n) {
        r->overflow = true;
        return NULL;
    }
    const uint8_t *p = &r->buf[r->offset];
    r->offset += n;
    return p;
}

static uint8_t get_uint8(uplink_reader_t *r) {
    const uint8_t *p = consume(r, 1);
    return p ? p[0] : 0;
}

static uint16_t get_uint16(uplink_reader_t *r) {
    const uint8_t *p = consume(r, 2);
    return p ? (uint16_t)((p[0] << 8) | p[1]) : 0;
}

static uint32_t get_uint32(uplink_reader_t *r) {
    const uint8_t *p = consume(r, 4);
    return p ? ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3] : 0;
}

static float get_float(uplink_reader_t *r) {
    uint32_t bits = get_uint32(r);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static double get_double(uplink_reader_t *r) {
    const uint64_t high = get_uint32(r);
    const uint64_t bits = (high << 32) | get_uint32(r);
    double value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

/* ---------- PARSING ---------- */

/**
 * Parses one command (type, data size and data) from r into cmd
 *
 * \return true on failure (out of bytes, unknown type, wrong data size, or invalid data), else false
 */
static bool parse_command(uplink_reader_t *r, uplink_parsed_cmd_t *cmd) {
    cmd->type = get_uint16(r);
    cmd->data_size = get_uint32(r);
    if (r->overflow || cmd->type >= UPLINK_CMD_COUNT) {
        return true;
    }
    if (cmd->data_size != command_data_sizes[cmd->type]) {
        return true;
    }

    cmd->data = consume(r, cmd->data_size);
    if (cmd->data == NULL) {
        return true; // the command's data runs past the end of the uplink
    }

    // Decode the data, which we know is exactly the right size
    uplink_reader_t data = {.buf = cmd->data, .size = cmd->data_size};
    switch (cmd->type) {
        case ENABLE_DISABLE_DEVICE:
            cmd->args.device_state.device = get_uint16(&data);
            cmd->args.device_state.enabled = get_uint8(&data);
            if (cmd->args.device_state.device >= NUM_DEVICES || cmd->args.device_state.enabled > 1) {
                return true;
            }
            break;
        case UPDATE_DISPLAY:
            break; // the bitmap is used straight from cmd->data
        case TAKE_IV_CURVE:
            cmd->args.iv_sampling_resolution = get_uint32(&data);
            break;
        case SEND_IV_CURVE:
            break; // its byte has no meaning
        case TRANSMIT_ON_OFF:
            // TODO: the sheet doesn't say what this byte means (its data is N/A), or whether transmit should be turned
            // on/off with this command at all or only through PUSP notifications (see PUSP_NOTIF_DISABLE_TX)
            cmd->args.transmit = get_uint8(&data);
            break;
        case REBOOT:
            cmd->args.reboot = get_uint8(&data);
            break;
        case TAKE_PHOTO:
            cmd->args.photo_timestamp = get_uint32(&data);
            break;
        case SEND_PHOTO:
            cmd->args.photo_count = (int32_t)get_uint32(&data);
            break;
        case SET_KEPLER_COEFF:
            for (size_t i = 0; i < UPLINK_KEPLER_COEFFICIENTS; i++) {
                cmd->args.kepler_coefficients[i] = get_float(&data);
            }
            break;
        case SET_UNIX_TIME:
            cmd->args.unix_time = get_uint32(&data);
            break;
        case SET_ADCS_OP_MODE:
            cmd->args.adcs_op_mode = get_uint16(&data);
            if (cmd->args.adcs_op_mode >= TEL_ADCS_OPMODE_COUNT) {
                return true;
            }
            break;
        case ADCS_UPDATE_PARAMS:
            uplink_decode_adcs_parameters(cmd->data, &cmd->args.adcs_parameters);
            break;
        case SET_PWR_MODE:
            cmd->args.power_mode = get_uint16(&data);
            if (cmd->args.power_mode >= NUM_POWER_OVERRIDES) {
                return true;
            }
            break;
        case SET_ADCS_CONFIG: {
            uplink_adcs_config_t *const c = &cmd->args.adcs_config;
            uplink_decode_adcs_config(cmd->data, c);
            // The maps themselves are checked by body_set_sensor_maps() in the ADCS task (each sensor axis once, gyro a
            // proper rotation); here only what the format itself rules out
            if (c->apply == 0u || (c->apply & ~UPLINK_ADCS_CONFIG_APPLY_MASK) != 0u ||
                (c->coil_config & ~UPLINK_ADCS_COIL_CONFIG_MASK) != 0u) {
                return true;
            }
            break;
        }
        case ADCS_OVERRIDE: {
            uplink_adcs_override_t *const o = &cmd->args.adcs_override;
            uplink_decode_adcs_override(cmd->data, o);
            const bool cancel = o->kind == UPLINK_ADCS_OVERRIDE_CANCEL;
            if (o->kind >= UPLINK_ADCS_OVERRIDE_KIND_COUNT || (cancel && o->minutes != 0u) ||
                (!cancel && (o->minutes == 0u || o->minutes > UPLINK_ADCS_OVERRIDE_MAX_MINUTES))) {
                return true;
            }
            break;
        }
        default:
            return true;
    }
    return false;
}

void uplink_decode_adcs_parameters(const uint8_t *data, uplink_adcs_parameters_t *out) {
    uplink_reader_t r = {.buf = data, .size = UPLINK_ADCS_PARAMETERS_SIZE};
    out->epoch_jd = get_double(&r);
    out->inclination = get_float(&r);
    out->raan = get_float(&r);
    out->eccentricity = get_float(&r);
    out->argument_of_perigee = get_float(&r);
    out->mean_anomaly = get_float(&r);
    out->mean_motion = get_float(&r);
    out->bstar = get_float(&r);
}

void uplink_decode_adcs_config(const uint8_t *data, uplink_adcs_config_t *out) {
    uplink_reader_t r = {.buf = data, .size = UPLINK_ADCS_CONFIG_SIZE};
    out->apply = get_uint8(&r);
    for (size_t i = 0; i < 3; i++) {
        out->mag_map[i] = (int8_t)get_uint8(&r);
    }
    for (size_t i = 0; i < 3; i++) {
        out->gyro_map[i] = (int8_t)get_uint8(&r);
    }
    out->coil_config = get_uint8(&r);
}

void uplink_decode_adcs_override(const uint8_t *data, uplink_adcs_override_t *out) {
    uplink_reader_t r = {.buf = data, .size = UPLINK_ADCS_OVERRIDE_SIZE};
    out->kind = get_uint8(&r);
    out->minutes = get_uint16(&r);
}

bool uplink_packet_parse(uplink_packet_t *packet, const uint8_t *buf, size_t len) {
    if (packet == NULL || buf == NULL) {
        return true;
    }

    uplink_reader_t r = {.buf = buf, .size = len};

    // ~~~ Preamble ~~~
    const uint8_t *callsign = consume(&r, UPLINK_CALLSIGN_LENGTH);
    packet->message_size = get_uint32(&r);
    packet->n_cmds = get_uint16(&r);
    packet->timestamp = get_uint32(&r);
    if (r.overflow) {
        return true; // too short to hold the preamble
    }
    memcpy(packet->callsign, callsign, UPLINK_CALLSIGN_LENGTH);

    if (memcmp(packet->callsign, UPLINK_CALLSIGN, UPLINK_CALLSIGN_LENGTH) != 0) {
        return true; // not from our ground station
    }
    if (packet->message_size > len - UPLINK_PREAMBLE_SIZE || packet->n_cmds > UPLINK_MAX_CMDS) {
        return true;
    }
    r.size = UPLINK_PREAMBLE_SIZE + packet->message_size; // bytes past the end given by message_size are ignored

    // ~~~ Commands ~~~
    for (uint16_t i = 0; i < packet->n_cmds; i++) {
        if (parse_command(&r, &packet->cmds[i])) {
            return true;
        }
    }

    if (r.offset != r.size) {
        return true; // bytes left over after the last command
    }
    return false;
}
