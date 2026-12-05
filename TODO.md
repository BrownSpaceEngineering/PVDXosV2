# TODO

Open items for CFDP, radio, and integration. UHF hardware/RF items are listed in `src/tasks/uhf_radio/uhf_radio_main.c`.

## Blocking
- ADCS uplink commands: handled in `exec_command_adcs()` on `adcs-integration` (`SET_KEPLER_COEFF` is ignored with a warning). Decide which ADCS_UPDATE_PARAMS format wins: main / `adcs-integration` (36-byte TLE, `CMD_DATA_UPLINK`) or `radio-task` (40 bytes, saved to MRAM).
- Merge `origin/adcs-body-integration` (newest ADCS; `main` has nothing new). Commit first; expect conflicts in `device_checks.c`, `cfdp_utils.c`.

## Data to downlink
- Camera task uses `capture_rtt()`; switch to `capture_mram()`.
- `PEROVSKITE_LOG_ONLY` is defined, so sweeps aren't saved to MRAM.
- Perovskite sweeps aren't CRC-checked before downlink (needs an incremental `crc32()`).
- Nothing stops a capture/sweep overwriting a file mid-transfer.

## Downlink
- Send pictures: only the last image is kept; a count > 1 sends one.
- Send IV curve: only the newest sweep is sent; track unsent sequence numbers.
- `perovskite_data_ready_for_downlink` clears after any sweep is sent; clear only once all are.
- A FIN arriving after its txn was dropped (pass ended) doesn't clear the ready input.
- Duplicate send requests queue duplicate puts.
- IDLE → SBAND_TRANS is commented out in `states.c`; decide whether to re-enable.
- Metadata has no file names; the ground can only tell files apart by sequence number.

## Uplink
- Command numbers assume the sheet's table order from 0; confirm with the ground.
- `TRANSMIT_ON_OFF`: meaning of its byte; command or PUSP notifications only?
- Sheet gives no handling for Reboot or Set ADCS opmode; power mode values undefined.
- Enable/disable device rejects states other than 0/1; confirm.
- ADCS command struct TBD: rotation matrices, flip magnetorquer current, B-dot override, dipole command ("1(?) hour"). adcs-c already has `body_set_sensor_maps()` / `body_set_coil_config()`; see the proposal above `exec_command_adcs()` (must be persisted and re-applied after every `body_reset()`).
- Not routed to a task: enable/disable device (add to state machine inputs), take picture, take IV curve.
- Take IV curve: sweep can't use the sampling resolution (fixed 64 steps).
- Task manager drops Reboot, Transmit on/off, Set power mode.
- Error handling in all tasks; the ground isn't told when a command fails.
- Real callsign: `UPLINK_CALLSIGN` and `spp_wrap()`.

## Time
- After reboot, UTC is restored from the last save, so it lags. ADCS doesn't trust it: no pointing until the next ground packet sets the time (beacon flag `TEL_ADCS_FLAG_TIME_FROM_GROUND`).
- Sweeps taken before UTC is set keep timestamp 0.

## Testing
- No end-to-end CFDP test against the ground station; MRAM send path untested on hardware.
