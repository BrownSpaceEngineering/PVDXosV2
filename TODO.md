# TODO

Open items for CFDP, radio, and integration. UHF hardware/RF items are listed in `src/tasks/uhf_radio/uhf_radio_main.c`.

## Perovskite and downlink
- `PEROVSKITE_LOG_ONLY` (`globals.h:40`) is still defined: sweeps are never saved to MRAM, so Send IV curve finds nothing. Remove it.
- Sweeps aren't CRC-checked before downlink (needs an incremental `crc32()`).
- No capture interval: one sweep, then none until a downlink clears `perovskite_data_ready_for_downlink`. Capture every few hours.
- Send IV curve resends every sweep in MRAM, including delivered ones. Free a slot once its FIN arrives.
- `perovskite_data_ready_for_downlink` clears after any sweep is sent; clear only once all are (`cfdp_task.c:119`).
- A lost FIN (pass ended, S-band failed, uplink override) leaves the ready input set until the ground re-requests the file (`cfdp_task.c:107`). Decide whether the ground needs a way to clear it.
- Send pictures: only the last image is kept; a count > 1 sends one.
- Duplicate send requests queue duplicate puts.
- Metadata has no file names; the ground tells files apart only by sequence number.

## Radio and passes
- A mid-pass SYN that changes the pass type sends "pass down" then "pass up" (`uhf_state.c`), briefly dropping to IDLE: CFDP suspends and `uplink_commands_pass_exit()` can release a deferred REBOOT. Send one update that sets the new pass type.
- Leaving a pass can `fatal()`: `cfdp_park_if_stopped()` runs `radio_sband_close()` (up to ~6 s) before giving `stop_ack`, but the task manager waits only `CFDP_PARK_TIMEOUT_MS` (3 s). Ack before closing, or raise the timeout.
- A failed first S-band bring-up leaves the STXG2 powered: `sband_fail()` calls `radio_sband_close()` while the state is still `SBAND_OFF`, so `stxg2_power_off()` is skipped. Power off unconditionally.
- `UHF_TX_POWER` is 0 (was 10; `burn_uhf.c` still uses 10). Likely a leftover bench setting.
- PICTURE_CAPTURE and LOW_POWER_IDLE never move to a pass state, so a pass started there gets no CFDP. With AUTO at low battery the ground must send FORCE_HIGH.
- `STATE_PICTURE_CAPTURE` has no timeout: a failed display/camera request strands the satellite there. Add one like `PEROVSKITE_CAPTURE_TIMEOUT_MS`.
- A lost pass input update (task manager queue full) is only logged; a lost "pass ended" leaves a pass state until the next pass. Retry it.
- `RECOVERED_BATTERY_LEVEL` equals `LOW_BATTERY_LEVEL` (0.1): no IDLE/LOW_POWER_IDLE hysteresis.
- Only IDLE checks the battery; pass, perovskite and picture states have no low-power exit.
- `STATE_PICTURE_CAPTURE` triggers on `!photo_taken_for_downlink && in_sunlight`; radio-task used `image_ready_to_display && !photo_taken_for_downlink && !in_sunlight`. Confirm which is intended.
- A scheduled TAKE_PHOTO is cancelled by the next routine photo: `display_task.c:25` clears `override_take_photo` after every photo.
- Perovskite capture must reach a safe point within 3 s of `perovskite_prepare_suspend()`; check on hardware. Remove the stale "on_suspend" TODO in `perovskite_capture_next_state()`.

## Power override
- FORCE_HIGH never expires: nothing reads `POWER_FORCE_HIGH_DURATION_S`, though `states.h:73` and `pusp.h:36` say it does. Restore the timer or fix the comments.
- FORCE_LOW / AUTO aren't saved; every reset goes back to AUTO. Save to MRAM (TODO in `set_power_override()`).
- Not downlinked: needs a 2-bit telemetry field and sheet change (`telemetry.c:330`).
- Tune `POWER_FORCE_HIGH_DURATION_S` once pass lengths are known.
- FORCE_HIGH acts as a good battery, so IDLE may start a sweep or picture, not only a pass.

## Uplink (sheet / decisions)
- Uplink sheet numbers commands from 1; the `uplink_parse.h` enum starts at 0. ADCS_UPDATE_PARAMS size also needs checking against the sheet (36 vs. 40 bytes).
- `SET_ADCS_CONFIG` (13, 8 bytes) and `ADCS_OVERRIDE` (14, 3 bytes) are new types not on the sheet yet; ground software must adopt them.
- `TRANSMIT_ON_OFF` byte assumed 1 = on, 0 = off (TODO(temp)). Confirm.
- Set power mode values (0 AUTO, 1 FORCE_LOW, 2 FORCE_HIGH) need confirming; it applies only after the pass ends.
- No sheet handling for Set ADCS opmode.
- Enable/disable device: ignored until the device mock system; confirm it should reject states other than 0/1.
- `SET_KEPLER_COEFF` is ignored (ADCS takes a TLE).
- IV sampling resolution is RAM-only (resets to 64); decide whether to save it to MRAM.
- The ground isn't told when a command fails.
- Real callsign: `SAT_CALLSIGN` in `globals.h` is AC1VL, the ground station's, until the satellite has its own.

## S-band
- RF settings are placeholders (`radio_routing.c`): 2450 MHz, 5 Msps, MODCOD 1, 27 dBm. The flatsat needs 14-20 dBm, which the driver rejects.
- Framing is TODO(temp): ASM `0x1ACFFC1D` before each USLP frame, `0x00` fill to 4 bytes. The ground decoder must match.
- Confirm in the STXG2 USM that SPI can feed the encoder in Transmit mode (`stxg2_stream_begin()`); `sband/` docs are missing from PVDXdevref.
- Tune `RADIO_SBAND_TURN_MS` (5 s) and `RADIO_SBAND_RETRY_MS` (30 s).

## Ground station
- PUSP bit 2 (`PUSP_NOTIF_SBAND_PASS`) on the SYN picks a UHF + S-band pass; the ground keeps the UHF turn and receives CFDP PDUs on S-band.
- PUSP bits 3-4 carry the power override: `00` no change, `01` FORCE_LOW, `10` AUTO, `11` FORCE_HIGH.
- Perovskite sweeps have new `step_count` and `reserved` fields before `current`; update the decoder.
- On a UHF-only pass, images and sweeps come down on UHF (VCs 0 and 1).

## Time
- After reboot UTC is restored from the last save and lags; ADCS won't point until a ground packet sets the time.
- Sweeps taken before UTC is set keep timestamp 0.

## Testing
- No end-to-end CFDP test against the ground station; MRAM send path untested on hardware.
- PUSP, pass, uplink and power-override tests (`TESTS="pusp uplink states"`) build but haven't run on the board.
- No tests for pass state-machine inputs, deferred uplink commands, or the photo override.
- FORCE_HIGH expiry and the update reaching the task manager are untested on hardware.
