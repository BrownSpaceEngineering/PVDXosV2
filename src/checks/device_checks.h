/**
 * src/checks/device_checks.h
 *
 * header file for checking the state of hardware device for PVDX
 *
 * Created: 20251102 SUN
 * Authors: Zach Mahan
 */

#ifndef CHECKS_DEVICE_CHECKS
#define CHECKS_DEVICE_CHECKS

#include <stdbool.h>
#include <stdint.h>

#include "globals.h"

/*
 * ADDING A NEW DEVICE CHECK / PLEASE READ:
 * - Add a new `check_some_device` function protype at the top of the device_checks.c src file matching the signature bool fn(void)
 * - Fill in the definition at the bottom so that it returns true on success and otherwise false
 * - Add the function to the table of device check functions, you most likely be replacing a `NULL` entry
 * - Start each public operation of the device's driver with a `device_disabled()` gate that fills the outputs with safe
 *   placeholder values and returns SUCCESS, so code using a dead device keeps working without knowing
 * - Call `device_recheck_if_due()` from the loop of the task that owns the device
 * - Call `device_report_failure()` where an operation on the device fails, from the task that owns it (not while
 *   holding a bus mutex the check needs), so a device that dies after a good startup check gets disabled too
 * - Run a debug session to make sure it's working as expected
 */

// How often a task re-runs the check of a disabled device it owns
#ifndef DEVICE_RECHECK_INTERVAL_MS
#define DEVICE_RECHECK_INTERVAL_MS (5u * 60u * 1000u)
#endif

// Shortest time between two checks that device_report_failure() runs on a device, so a device failing on every call
// isn't checked on every call
#ifndef DEVICE_FAILURE_RECHECK_MS
#define DEVICE_FAILURE_RECHECK_MS (10u * 1000u)
#endif

/**
 * \brief to be run once on startup to check the health of each device
 * \return true when at least device has failed, else false
 */
bool check_all_devices_on_startup(void);

/**
 * \brief function to check devices by indexing into the `device_states` array through a device_ide_e
 */
bool check_device(device_id_t device_id);

/**
 * \brief simply unchecks a device so that the next check will re-run the device's check function
 */
void uncheck_device(device_id_t device_id);

/**
 * \brief useful if we want to ensure the next check of the device will re-run the device's check function
 * \return initial state (true/false) of checked, potentially useful for extra information on how a device might be misbehaving
 */
bool check_and_uncheck_device(device_id_t device_id);

/**
 * \brief true when the device's last check failed, or the ground disabled it: its driver calls are then no-ops that
 * return placeholder values. A device whose check hasn't run yet, or is running now, isn't disabled unless the ground
 * disabled it.
 */
bool device_disabled(device_id_t device_id);

/**
 * \brief re-runs the check of a disabled device once DEVICE_RECHECK_INTERVAL_MS has passed since its last check, so a
 * device that comes back is enabled again. Call it from the loop of the task that owns the device.
 */
void device_recheck_if_due(device_id_t device_id);

/**
 * \brief tells the device checks that an operation on a device failed. If the device is enabled, its check runs again
 * (unless it ran in the last DEVICE_FAILURE_RECHECK_MS), and a failed check disables it, after which
 * device_recheck_if_due() brings it back once it passes. Call it from the task that owns the device, not while holding
 * a bus mutex the check needs.
 * \return true if the device is disabled now
 */
bool device_report_failure(device_id_t device_id);

/**
 * \brief sets or clears the ground override of a device (the uplink's ENABLE_DISABLE_DEVICE). A ground-disabled device
 * is disabled whatever its check says: device_disabled() is true, its check never runs, and nothing re-enables it but
 * another call with enabled = true. Enabling clears the override and, if the device's last check failed, makes its
 * re-check due straight away. A change is only saved to MRAM by device_ground_overrides_save().
 * Disabling the thermistors drives both heaters off first, so a heater isn't left on with nothing controlling it.
 * \return false if the device can't be ground-disabled (it has no check function, so its drivers have no gates and
 * disabling it would do nothing), else true
 */
bool device_set_ground_override(device_id_t device_id, bool enabled);

/**
 * \brief true when the device has a check function, which is what lets it be disabled (by its check or the ground)
 */
bool device_has_check(device_id_t device_id);

/**
 * \brief true when the ground has disabled the device (device_set_ground_override())
 */
bool device_ground_disabled(device_id_t device_id);

/**
 * \brief saves which devices the ground has disabled to MRAM, if that changed since the last successful save (or a save
 * failed). Safe to call often: it only writes when there's something new. A NO_MRAM build saves nothing.
 * \return true if MRAM holds the current overrides (or there's no MRAM to save to)
 */
bool device_ground_overrides_save(void);

/**
 * \brief restores the ground overrides saved in MRAM, so a device the ground disabled stays disabled across a reboot.
 * Called once by main.c, before the startup device checks, so a ground-disabled device's check never runs. Without a
 * valid record (never saved, or no chip has a good copy) every device starts enabled.
 */
void device_ground_overrides_restore(void);

/**
 * gets the string corresponding to the name of a device, primarily for debugging purposes
 */
const char *device_name_of(device_id_t device_id);

#endif
