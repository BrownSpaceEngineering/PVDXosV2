/**
 * burn.h
 *
 * The antenna burn wire, all of it: its record in MRAM, the deployment policy and the pre-flight wipe. main.c and the
 * task manager only call these functions. The policy (counted on a mission clock that starts at the first boot, i.e.
 * on leaving the ISS, and persists across reboots in MRAM):
 *   - first attempt once at least 30 min have passed and the lowest battery pack is above 20%, or once 4 h have passed;
 *   - then one attempt an hour until 4 attempts (15 s each) have been made, then assume deployment and turn on ADCS;
 *   - one more 15 s burn at 30 h.
 * Nothing fires unless BURN_SEQUENCE is defined (globals.h).
 */

#ifndef BURN_H
#define BURN_H

// The bytes at the start of MRAM_REGION_BURN_RECORD that the burn record may use; main.c's reflash record follows them
#define BURN_RECORD_REGION_BYTES 0x100u

// Call right after mram_map_init(), before anything else touches the burn record. Loads the record, counts this boot
// and logs it. A WIPE_BURN_RECORD build instead wipes the record's region on every MRAM chip and never returns.
void burn_init(void);

// Call before the scheduler starts. In an armed build that hasn't finished its attempts, blocks through the wait and
// the hourly attempts (feeding the watchdog), so the OS, and with it ADCS, starts only after the last attempt.
void burn_deploy(void);

// Call about once a second from the task manager. Keeps the mission clock in MRAM and runs the 30 h burn without
// blocking: it turns the pin on, and turns it off on the call after 15 s have passed.
void burn_tick(void);

#endif // BURN_H
