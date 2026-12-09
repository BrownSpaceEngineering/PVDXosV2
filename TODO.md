# TODO

Open items for CFDP, radio, and integration. UHF hardware/RF items are listed in `src/tasks/uhf_radio/uhf_radio_main.c`.

## Data to downlink
- Camera task uses `capture_rtt()`; switch to `capture_mram()`.
- `PEROVSKITE_LOG_ONLY` is defined, so sweeps aren't saved to MRAM.
- Perovskite sweeps aren't CRC-checked before downlink (needs an incremental `crc32()`).

## Downlink
- Send pictures: only the last image is kept; a count > 1 sends one.
- Send IV curve sends every sweep in MRAM (up to 8, oldest first, one CFDP transaction each), including ones already delivered: nothing tracks delivery. Free a slot once its FIN arrives, so only undelivered sweeps are sent.
- `PEROVSKITE_LOG_ONLY` (`globals.h`) is still defined, so sweeps are never saved to MRAM and Send IV curve finds nothing. Remove it.
- Perovskite capture has no interval: one sweep, then none until a downlink clears `perovskite_data_ready_for_downlink`. Capture every few hours instead.
- `perovskite_data_ready_for_downlink` clears after any sweep is sent; clear only once all are.
- If the ground gets a whole file but its FIN is lost (pass ended, S-band failed, or an uplink overrode the send), the ready input stays set until the ground requests the file again. Transactions don't continue across passes, so a late FIN isn't expected. Decide whether the ground needs a way to clear it without a re-send.
- Duplicate send requests queue duplicate puts.
- Metadata has no file names; the ground can only tell files apart by sequence number.

## Uplink
- `TRANSMIT_ON_OFF` is a backup for the PUSP transmit flags; its byte is assumed 1 = on, 0 = off (TODO(temp)). Confirm with the sheet.
- Sheet gives no handling for Set ADCS opmode.
- Enable/disable device rejects states other than 0/1; confirm.
- ADCS_UPDATE_PARAMS is the 36-byte TLE only (main's format). The sheet's device rotation / flip current / B-dot override / dipole fields are instead two NEW uplink types, `SET_ADCS_CONFIG` (13, 8 bytes) and `ADCS_OVERRIDE` (14, 3 bytes), formats in `uplink_parse.h`. Not on the uplink sheet yet: the ground software and sheet must adopt the same numbers and layouts.
- `SET_KEPLER_COEFF` is ignored with a log line: ADCS takes a TLE.
- Enable/disable device: to be done through the device mock system. Ignored for now.
- Set power mode (u16: 0 = AUTO, 1 = FORCE_LOW, 2 = FORCE_HIGH) sets the same power override as the PUSP power bits, but only once the pass ends, so a FORCE_HIGH sent this way can't get the pass it's sent in. Confirm the values with the sheet.
- Take IV curve sets the sweep's sampling resolution (steps per pixel, 2-64). Kept in RAM only, so it goes back to 64 on reboot; decide whether to save it to MRAM.
- Error handling in all tasks; the ground isn't told when a command fails.
- Real callsign: `UPLINK_CALLSIGN` and `spp_wrap()`.

## Passes and the state machine
- A lost pass input update (task manager queue full) is only logged: a lost "pass ended" leaves the satellite in a pass state until the next pass. Retry it.
- `STATE_REFLASH` (from main) never leaves once its input update is applied: nothing clears `reflash_in_progress`, and the state does no reflash work yet. If it ever suspends the UHF task, it must also clear `uhf_pass_pending` / `sband_pass_pending` (or end the pass first).
- `RECOVERED_BATTERY_LEVEL` equals `LOW_BATTERY_LEVEL` (0.1), so there's no hysteresis between IDLE and LOW_POWER_IDLE.
- Only IDLE checks the battery: the pass, perovskite and picture states have no low-power exit (main dropped them), so a FORCE_LOW sent during a pass takes effect once it ends.
- With AUTO, no pass starts from LOW_POWER_IDLE (CFDP doesn't run there). The ground sends FORCE_HIGH to get one.
- `STATE_PICTURE_CAPTURE` triggers on `!photo_taken_for_downlink && in_sunlight` (main); radio-task used `image_ready_to_display && !photo_taken_for_downlink && !in_sunlight`. Confirm which is intended.
- A pass that starts during a picture waits until it finishes. Perovskite capture now leaves for a pass, stopping mid-sweep through `perovskite_prepare_suspend()`; it must reach a safe point within 3 s or the task manager `fatal()`s. Check on hardware. (The "perov task needs to implement on_suspend" TODO in `perovskite_capture_next_state()` is stale.)
- CFDP's safe-suspend timeout is 3 s, but an STXG2 mode change can take up to 4 s; a misbehaving S-band radio while leaving a pass would `fatal()`.
- A restart SYN of the same pass type still gets a SYN_ACK and stays in the same pass (not ignored outright, since the ground would retry forever).
- `STATE_PICTURE_CAPTURE` has no timeout: if the display update or camera request fails, no photo is ever reported, so the satellite stays there and no pass state can start. Add one, like `PEROVSKITE_CAPTURE_TIMEOUT_MS`.

## Power override
- Persistence: FORCE_LOW / AUTO aren't saved, so every reset (and every FORCE_HIGH expiry) goes back to AUTO. Save them to MRAM when they change and load them at boot (TODO in `set_power_override()`, `state_machine.c`).
- Telemetry: the power override isn't downlinked, so the ground can't confirm it took effect. Needs a 2-bit field and a telemetry sheet change (TODO in `telemetry_update_state_inputs()`).
- FORCE_HIGH lasts `POWER_FORCE_HIGH_DURATION_S` (1 hour, `states.h`) from the last directive carrying it. Tune once pass lengths are known.
- FORCE_HIGH acts as if the battery were fine, so IDLE may also start a perovskite sweep or picture while it lasts, not only a pass.

## S-band
- RF settings are placeholders (TODO(temp) in `radio_routing.c`): 2450 MHz, 5 Msps, MODCOD 1, 27 dBm. The flatsat needs 14-20 dBm, which the driver rejects.
- Framing is TODO(temp): CCSDS ASM `0x1ACFFC1D` before each USLP frame, `0x00` fill to 4 bytes. The ground decoder must match.
- Confirm in the STXG2 USM that SPI can feed the encoder in Transmit mode (`stxg2_stream_begin()`). The `sband/` docs are missing from the local PVDXdevref checkout.
- Tune `RADIO_SBAND_TURN_MS` (5 s timed retransmit turn on S-band passes) and `RADIO_SBAND_RETRY_MS` (30 s bring-up retry).

## Ground station
- PUSP: `PUSP_NOTIF_SBAND_PASS` (bit 2) on the SYN picks a UHF + S-band pass; on that pass the ground must keep the UHF turn and receive every CFDP PDU on S-band.
- PUSP: power override in bits 3-4 of every directive: `00` no change, `01` FORCE_LOW, `10` AUTO, `11` FORCE_HIGH. Leave them `00` unless changing the mode. To get a pass at low battery, send FORCE_HIGH on the SYN (or an NTF before it).
- Perovskite sweeps have a new `step_count` field (and `reserved`) before `current`; update the decoder. Sweeps saved before the change are rejected.
- On a UHF-only pass, images and perovskite sweeps come down on UHF (VCs 0 and 1).

## Time
- After reboot, UTC is restored from the last save, so it lags. ADCS doesn't trust it: no pointing until the next ground packet sets the time (beacon flag `TEL_ADCS_FLAG_TIME_FROM_GROUND`).
- Sweeps taken before UTC is set keep timestamp 0.

## Testing
- No end-to-end CFDP test against the ground station; MRAM send path untested on hardware.
- The new PUSP/pass tests haven't been run on the board (`make test` builds; results come over RTT).
- No tests for the pass state-machine inputs (`uhf_set_pass()` skips the update before the scheduler starts), the deferred uplink commands, or the photo override.
- Power override: the PUSP decoding, `SET_PWR_MODE` parsing and the IDLE / LOW_POWER_IDLE transitions are tested (`TESTS="pusp uplink states"`), but not run on the board yet. FORCE_HIGH expiry and the update reaching the task manager are untested (the task manager doesn't run before the scheduler); check on hardware with a shortened `POWER_FORCE_HIGH_DURATION_S`.

## Ultraview findingd 
Radio and pass handling

1. A mid-pass SYN that changes the pass type briefly drops the satellite to IDLE (src/tasks/uhf_radio/uhf_state.c:130-132). uhf_link_check() sends a "pass down" update and then a "pass up" one, both from the same static uhf_pass_inputs. The task manager runs at a higher priority than the UHF task, so it acts on the first update straight away.
   - It drops to IDLE, which suspends CFDP and runs uplink_commands_pass_exit() in the middle of the pass.
   - That can release a deferred REBOOT, which then lets the watchdog reset the satellite.
   - The comments in states.c say the pass states switch directly to each other; this path doesn't.
   - Fix: send one update that sets the new pass type directly.
2. A slow STXG2 can cause a fatal() when a pass ends (src/tasks/cfdp/cfdp_main.c:27, :205). The task manager waits only 3 s (CFDP_PARK_TIMEOUT_MS) for CFDP to confirm it has stopped.
   - S-band bring-up can block for about 4 s: two mode polls of up to 2 s each.
   - radio_sband_close() runs before the confirmation is sent and can take up to about 6 s.
   - Fix: send the confirmation before closing the STXG2, or raise the timeout to the real worst case.
3. A failed first S-band bring-up leaves the STXG2 powered (src/tasks/cfdp/radio_routing.c:259-266). sband_fail() calls radio_sband_close() while the state is still SBAND_OFF, so stxg2_power_off() is skipped. The radio can stay on for up to the 30 s retry, possibly in a mode that can transmit.
   - Fix: call stxg2_power_off() unconditionally in sband_fail().
4. Passes that start in REFLASH, PICTURE_CAPTURE or LOW_POWER_IDLE get no CFDP (src/states.c:223/232/238). None of these states moves to a pass state when one is pending.
   - REFLASH is the worst case: reflash_in_progress is never cleared. After an hour of uptime the satellite enters REFLASH and CFDP stays off until the next reboot, so no uplinks or downlinks happen.
5. A FORCE_HIGH power override never expires (src/states.h:45, state_machine.c:160). POWER_FORCE_HIGH_DURATION_S is defined and documented, but no code reads it. If the ground sets FORCE_HIGH and then loses contact, the satellite never enters low-power mode and could run the battery down to a brownout.
   - Your latest commit (e0fce09) removed the timer implementation from state_machine.c. If that was deliberate, the comments in states.h, pusp.h and uplink_commands.c are now wrong.
6. UHF transmit power dropped from 10 to 0 (src/tasks/uhf_radio/uhf_radio_task.h:27), and the explanatory comment was removed. That's about 10 dB less than before and than burn_uhf.c, which still uses 10. It looks like a leftover bench setting.

Other

7. A scheduled TAKE_PHOTO is cancelled by the next ordinary photo (display_task.c:22-25). override_take_photo is cleared after every photo, including routine sunlit ones taken before the scheduled time.
8. The new uplink command sheet doesn't match the parser. The CSV numbers the commands from 1, but the uplink_parse.h enum starts at 0. The sheet also gives ADCS Update Parameters as 36 bytes, while the parser expects 40. A ground encoder built from the sheet would have its uplinks rejected or misread.
9. NO_MRAM=1 builds no longer link. The new mram_record_save() calls in uplink_commands.c:105 and display_task.c:141 aren't wrapped in #ifdef NO_MRAM. I know you don't build that config, but the repo instructions say every MRAM user must skip its MRAM calls under that flag.
10. Removing OPERATION_SET_ADCS_OP_MODE from globals.h:114 renumbers every later operation, which breaks the rule that new operations are appended so existing values stay the same. Logs and ground tools that decode operation numbers will show the wrong names.

I'd fix 1–3 and 6 first, since they're in the radio code itself; 4 and 5 can cost you whole passes or the battery. Do you want me to verify and fix those?
