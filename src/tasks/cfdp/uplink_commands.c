#include "uplink_commands.h"

#include <string.h>

#include "cfdp_task.h"
#include "cfdp_utils.h"
#include "checks/device_checks.h"
#include "drivers/mram/mram_map.h"
#include "globals.h"
#include "libraries/cmd_dispatcher/cmd_dispatcher.h"
#include "logging.h"
#include "state_machine.h"
#include "task_list.h"
#include "tasks/adcs/adcs_task.h"
#include "tasks/display/display_task.h"
#include "tasks/perovskite/perovskite_task.h"
#include "tasks/uhf_radio/uhf_radio_task.h"
#include "telemetry/telemetry.h"

/*
 * Commands for ADCS and CFDP are sent straight away. Every other command is for a task that doesn't run during a pass,
 * so it's turned into what it should change and kept in `pending` until the pass ends: uplink_commands_pass_exit(), run
 * by the CFDP task as it's suspended on leaving the pass state, sends it. Commands take what they need from the uplink as
 * they're parsed (the UPDATE_DISPLAY bitmap goes to MRAM), so nothing points into cfdp_file_buff once this returns.
 */
static struct {
    input_update_data_t inputs; // State machine inputs to update. input_update_bitmask lists the ones set this pass
    bool step_count_set;        // TAKE_IV_CURVE
    uint32_t step_count;
    bool transmit_set; // TRANSMIT_ON_OFF
    bool transmit;
    bool reboot; // REBOOT
    // ENABLE_DISABLE_DEVICE: bit n of devices_set is set if device n was toggled this pass, and its bit in
    // devices_enabled holds the last state asked for
    uint16_t devices_set;
    uint16_t devices_enabled;
} pending;

_Static_assert(NUM_DEVICES <= 16, "pending.devices_set must have a bit for each device");

// The inputs sent at the last pass exit. A copy, since the task manager reads it after the command is sent (see
// get_state_input_update_command()), while `pending` starts filling again in the next pass
static input_update_data_t pass_exit_inputs;

/*
 * SEND_PHOTO and SEND_IV_CURVE are run here, in the CFDP task, instead of being sent to the camera or perovskite
 * task: those are only enabled in some states, while the CFDP task always is (when in a pass, and thus recieving a command). Each checks
 * that there's data in MRAM to send, then queues a put to the CFDP task, which starts it once the transaction in progress (e.g. this
 * uplink) is done.
 */

// Queues a put of a file, if it's in MRAM
static void uplink_queue_put(cfdp_file_t file, uint8_t index, radio_stream_t stream) {
    cfdp_put_t put = {.file = (uint8_t)file, .index = index, .stream = (uint8_t)stream};
    mram_region_t region;
    uint32_t offset;
    uint32_t size;
    if (cfdp_find_file(&put, &region, &offset, &size) != SUCCESS) {
        info("uplink: no file %u (index %u) in MRAM to send\n", file, index);
        return;
    }

    command_t cmd = get_cfdp_put_command(file, index, stream);
    status_t status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        warning("uplink: failed to queue put of file %u (status %d)\n", file, status);
        return;
    }
    info("uplink: queued put of file %u (index %u), %lu bytes\n", file, index, size);
}

static void uplink_send_photo(int32_t photo_count) {
    if (photo_count <= 0) {
        warning("uplink: asked to send %ld pictures, sending none\n", photo_count);
        return;
    }
    // TODO: MRAM only holds the last picture capture_mram() took, so that's all that's sent, however many are asked for
    if (photo_count > 1) {
        warning("uplink: asked to send %ld pictures, but only the last one is kept\n", photo_count);
    }
    uplink_queue_put(CFDP_FILE_IMAGE, 0, RADIO_STREAM_IMAGE);
}

// Sends every sweep in MRAM, oldest first, one CFDP transaction (put) each. The CFDP task runs them one after another;
// the ground tells them apart by sequence number. Sweeps already delivered are sent again: nothing tracks delivery yet
static void uplink_send_iv_curve(void) {
    uint8_t slots[PEROVSKITE_SLOT_COUNT];
    const uint8_t count = perovskite_sweep_slots_oldest_first(slots);
    if (count == 0) {
        info("uplink: no IV curve in MRAM to send\n");
        return;
    }
    info("uplink: sending %u IV curves\n", count);
    for (uint8_t i = 0; i < count; i++) {
        uplink_queue_put(CFDP_FILE_PEROVSKITE, slots[i], RADIO_STREAM_PEROVSKITE);
    }
}

// Sends a command whose data fits in the command itself, so it doesn't hold the uplink buffer
static void uplink_send_direct(command_t cmd) {
    status_t status = enqueue_command(&cmd);
    if (status != SUCCESS) {
        warning("uplink: operation %d not sent (status %d)\n", cmd.operation, status);
    }
}

_Static_assert(UPLINK_ADCS_CONFIG_SIZE <= sizeof(((command_data_t *)0)->adcs_uplink), "SET_ADCS_CONFIG data must fit a command");
_Static_assert(UPLINK_ADCS_OVERRIDE_SIZE <= sizeof(((command_data_t *)0)->adcs_uplink), "ADCS_OVERRIDE data must fit a command");

// Sends an ADCS command with a copy of its uplinked data (small enough to fit in the command), which the ADCS task
// decodes with uplink_decode_adcs_config() / uplink_decode_adcs_override()
static void uplink_send_adcs_bytes(operation_t op, const uplink_parsed_cmd_t *parsed) {
    command_t cmd = {.target = p_adcs_task, .operation = op, .data_type = CMD_DATA_ADCS_UPLINK, .result = PROCESSING};
    memcpy(cmd.data.adcs_uplink, parsed->data, parsed->data_size);
    uplink_send_direct(cmd);
}

void uplink_commands_dispatch(const uint8_t *data, size_t n) {
    if (data == NULL) {
        return;
    }

    static uplink_packet_t packet; // static, since it is too big for the CFDP task's stack
    if (uplink_packet_parse(&packet, data, n)) {
        warning("uplink: rejected malformed uplink of %lu bytes\n", n);
        return;
    }
    telemetry_update_command(packet.timestamp);

    for (uint16_t i = 0; i < packet.n_cmds; i++) {
        const uplink_parsed_cmd_t *parsed = &packet.cmds[i];

        switch (parsed->type) {
            /* ---- Sent straight away: ADCS and CFDP ---- */
            case SEND_IV_CURVE:
                uplink_send_iv_curve();
                break;
            case SEND_PHOTO:
                uplink_send_photo(parsed->args.photo_count);
                break;
            case SET_KEPLER_COEFF:
                // ADCS propagates a TLE with SGP4 and has no use for Kepler coefficients: nothing runs this
                info("uplink: SET_KEPLER_COEFF ignored, ADCS takes a TLE (ADCS_UPDATE_PARAMS)\n");
                break;
            case SET_UNIX_TIME:
                // Ground time: ADCS trusts the clock once it's set this way (see OPERATION_ADCS_SET_UTC)
                uplink_send_direct(get_adcs_set_utc_command(parsed->args.unix_time));
                break;
            case SET_ADCS_OP_MODE:
                uplink_send_direct(parsed->args.adcs_op_mode == TEL_ADCS_OPMODE_DETUMBLE_ONLY ? get_adcs_detumble_only_command()
                                                                                              : get_adcs_do_point_command());
                break;
            case ADCS_UPDATE_PARAMS: {
                // A TLE doesn't fit in a command: it waits in the ADCS task, which checks it with offer_tle() and saves
                // it to MRAM only once accepted
                adcs_tle_t tle;
                adcs_tle_from_uplink(&parsed->args.adcs_parameters, &tle);
                const status_t status = adcs_uplink_tle(&tle);
                if (status != SUCCESS) {
                    warning("uplink: ADCS_UPDATE_PARAMS not sent (status %d)\n", status);
                }
                break;
            }
            case SET_ADCS_CONFIG:
                uplink_send_adcs_bytes(OPERATION_ADCS_SET_CONFIG, parsed);
                break;
            case ADCS_OVERRIDE:
                uplink_send_adcs_bytes(OPERATION_ADCS_OVERRIDE, parsed);
                break;

            /* ---- Kept until the pass ends ---- */
            case UPDATE_DISPLAY:
                // Saved now, while the uplink is still in cfdp_file_buff. Once the pass ends the student picture state
                // shows it and photographs it (when in eclipse and no photo is waiting for downlink)
                if (display_store_image((const color_t *)parsed->data) == SUCCESS) {
                    pending.inputs.input_update_bitmask |= INPUT_UPDATE_BIT(IMAGE_READY_DISPLAY_UPDATE);
                    pending.inputs.new_values.image_ready_to_display = true;
                    info("uplink: display image saved, shown once the pass ends\n");
                }
                break;
            case TAKE_PHOTO:
                // STATE_PICTURE_CAPTURE takes the student picture at this time, whatever else is going on
                pending.inputs.input_update_bitmask |= INPUT_UPDATE_BIT(OVERRIDE_TAKE_PHOTO_UPDATE);
                pending.inputs.new_values.override_take_photo = true;
                pending.inputs.new_values.override_photo_time = parsed->args.photo_timestamp;
                info("uplink: photo override at %lu once the pass ends\n", (unsigned long)parsed->args.photo_timestamp);
                break;
            case TAKE_IV_CURVE:
                // Only sets the sampling resolution of the following sweeps; it doesn't start one
                pending.step_count_set = true;
                pending.step_count = parsed->args.iv_sampling_resolution;
                break;
            case TRANSMIT_ON_OFF:
                // Backup for PUSP_NOTIF_ENABLE_TX / PUSP_NOTIF_DISABLE_TX. TODO(temp): 1 = on, 0 = off, until the sheet
                // gives this byte a meaning
                if (parsed->args.transmit > 1) {
                    warning("uplink: TRANSMIT_ON_OFF with value %u ignored, expected 0 or 1\n", parsed->args.transmit);
                    break;
                }
                pending.transmit_set = true;
                pending.transmit = parsed->args.transmit == 1;
                break;
            case REBOOT:
                if (parsed->args.reboot != 0) {
                    pending.reboot = true;
                    info("uplink: reboot once the pass ends\n");
                }
                break;
            case SET_PWR_MODE:
                // The same power override as the PUSP power bits, from a different entry point. Those take effect when
                // received; this one, like every kept command, once the pass ends (so a FORCE_HIGH's hour starts then)
                pending.inputs.input_update_bitmask |= INPUT_UPDATE_BIT(POWER_STATE_OVERRIDE_UPDATE);
                pending.inputs.new_values.power_state_override = (power_override_t)parsed->args.power_mode;
                info("uplink: power override %u once the pass ends\n", parsed->args.power_mode);
                break;
            case ENABLE_DISABLE_DEVICE: {
                // Applied once the pass ends, so a device in use during the pass (S-band) isn't cut off mid-pass. The
                // last state asked for a device in this pass is the one applied
                const device_id_t device = (device_id_t)parsed->args.device_state.device; // < NUM_DEVICES, checked by the parser
                if (!device_has_check(device)) {
                    warning("uplink: %s has no device check, so it can't be disabled; ignored\n", device_name_of(device));
                    break;
                }
                const uint16_t bit = (uint16_t)(1u << device);
                pending.devices_set |= bit;
                if (parsed->args.device_state.enabled) {
                    pending.devices_enabled |= bit;
                } else {
                    pending.devices_enabled &= (uint16_t)~bit;
                }
                info("uplink: %s %s once the pass ends\n", device_name_of(device),
                     parsed->args.device_state.enabled ? "enabled" : "disabled");
                break;
            }
            default:
                break; // uplink_packet_parse already rejects unknown types
        }
    }
}

void uplink_commands_pass_exit(void) {
    if (pending.inputs.input_update_bitmask != 0) {
        pass_exit_inputs = pending.inputs;
        command_t cmd = get_state_input_update_command(&pass_exit_inputs);
        const status_t status = enqueue_command(&cmd);
        if (status != SUCCESS) {
            warning("uplink: failed to send the pass's state machine updates (status %d)\n", status);
        }
    }
    if (pending.step_count_set) {
        perovskite_set_step_count(pending.step_count);
    }
    if (pending.transmit_set) {
        uhf_request_transmit(pending.transmit);
    }
    for (device_id_t device = 0; device < NUM_DEVICES; device++) {
        const uint16_t bit = (uint16_t)(1u << device);
        if ((pending.devices_set & bit) != 0u) {
            (void)device_set_ground_override(device, (pending.devices_enabled & bit) != 0u); // checked when dispatched
        }
    }
    // Every pass, so a save that failed (e.g. MRAM busy or failed) is retried at the next one
    (void)device_ground_overrides_save();
    // Last, since the task manager stops once it gets it
    if (pending.reboot) {
        uplink_send_direct(
            (command_t){.target = p_task_manager_task, .operation = OPERATION_REBOOT, .data_type = CMD_DATA_NONE, .result = PROCESSING});
    }
    pending = (typeof(pending)){0};
}
