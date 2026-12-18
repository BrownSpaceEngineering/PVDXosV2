/**
 * globals.h
 *
 * Defines global datatypes, structures and headers.
 *
 * Created:
 * Authors: Siddharta Laloux, Zach Mahan, Aanya K Agrawal
 */

#ifndef GLOBALS_H
#define GLOBALS_H

#include <FreeRTOS.h>
#include <queue.h>
#include <stdbool.h>
#include <stdint.h>
#include <task.h>

/* ---------- BUILD MODE ---------- */

// Comment out to build the normal OS instead of the burn sequence (device checks, 30 min wait, wait for battery
// charge, burn pin on, post-burn steps, idle; see main.c). Defined here rather than in main.c so that drivers can see
// it too.
// #define BURN_SEQUENCE

// Uncomment to arm the burn sequence in main.c (deploy wait, charge wait, firings). Left commented out, bench boots skip
// it and write only boot_count to the burn record in MRAM, leaving its waits, firings and burned flag as they were.
// #define BURN_SEQUENCE_FIRE_BURN_WIRE

// Uncomment to make the burn sequence's startup camera check also capture a picture over RTT channel 2
#define BURN_SEQUENCE_CAMERA_CHECK_CAPTURE

// UHF settings shared by the radio task and the burn sequence's UHF, so the two can't drift apart
#define UHF_FREQ_HZ 437765000UL
#define UHF_TX_POWER 10 // RF09_PAC.TXPWR, 0-31 in 1 dB steps (31 is about +14.5 dBm out of the AT86RF215)

#define BURN_UHF_MODE_BEACON 0
#define BURN_UHF_MODE_LINK 1
#define BURN_UHF_MODE_OFF 2
#define BURN_SEQUENCE_UHF_MODE BURN_UHF_MODE_OFF

// Comment out to save perovskite sweeps to MRAM. While defined, the perovskite task only logs its readings over RTT
// and never touches MRAM, so nothing it measures survives a reboot.
// #define PEROVSKITE_LOG_ONLY

/* ---------- LOGGING CONSTANTS ---------- */

#if defined(RELEASE)
    #define DEFAULT_LOG_LEVEL INFO // The default log level for the system on release builds
#else
    #define DEFAULT_LOG_LEVEL DEBUG // The default log level for the system for debug and unit test builds
#endif

// How big the RTT buffer is for logging (the host drains it regularly; lines that don't fit are dropped). Dev builds log
// at DEBUG, faster than a 2 KB buffer drains, so they get a bigger one. RAM is tight, and nobody reads RTT in orbit
#ifdef DEVBUILD
    #define SEGGER_RTT_LOG_BUFFER_SIZE 16384
#else
    #define SEGGER_RTT_LOG_BUFFER_SIZE 2048
#endif

/* ---------- CALLSIGNS ---------- */

// Each is 6 characters, padded with spaces if shorter, and is sent and compared exactly as written (no terminator)
#define SAT_CALLSIGN "AC1VL "    // The satellite's own: in every frame it sends (SPP downlinks, the burn sequence's beacons)
#define GROUND_CALLSIGN "AC1VL " // The ground station's: an uplink (file or SPP packet) is refused without it
#define CALLSIGN_LENGTH 6
_Static_assert(sizeof(SAT_CALLSIGN) - 1 == CALLSIGN_LENGTH, "SAT_CALLSIGN must be 6 characters, padded with spaces");
_Static_assert(sizeof(GROUND_CALLSIGN) - 1 == CALLSIGN_LENGTH, "GROUND_CALLSIGN must be 6 characters, padded with spaces");

/* ---------- TASK CONSTANTS ---------- */

#define TASK_STACK_OVERFLOW_PADDING 16            // Buffer for the stack size so that overflow doesn't corrupt any TCBs
#define COMMAND_QUEUE_MAX_COMMANDS 30             // Maximum number of commands that can be queued at once for any task
#define COMMAND_QUEUE_ITEM_SIZE sizeof(command_t) // Size of each item in command queues

/* ---------- ENUMS ---------- */

// An enum to represent the different statuses that a function can return
typedef enum {
    // Standard Responses
    PROCESSING = 0,   // Function is still processing and will return a result later
    NO_STATUS_RETURN, // Function does not return a status, so don't check it
    SUCCESS,

    // Error Responses
    ERROR_READ_FAILED,
    ERROR_WRITE_FAILED,
    ERROR_BAD_ARGS,
    ERROR_SPI_TRANSFER_FAILED,
    ERROR_I2C_FAILED,
    ERROR_TASK_DISABLED,
    ERROR_BAD_TARGET,
    ERROR_QUEUE_ERROR,
    ERROR_SANITY_CHECK_FAILED,
    ERROR_PROCESSING_FAILED,
    ERROR_NOT_READY,
} status_t;

// An enum to represent the different operations that tasks can perform (contained within a command_t)
// NOTE: The same operation can have different meanings depending on the target task
typedef enum {
    // General operations (can be overloaded by any task)
    OPERATION_POWER_OFF = 0,
    OPERATION_ENABLE_DISABLE_DEVICE, // p_data: NULL

    // Watchdog operations
    OPERATION_CHECKIN, // p_data: TaskHandle_t *handle

    // Task-Manager operations
    OPERATION_INIT_SUBTASKS,   // p_data: NULL
    OPERATION_ENABLE_SUBTASK,  // p_data: TaskHandle_t *handle
    OPERATION_DISABLE_SUBTASK, // p_data: TaskHandle_t *handle
    OPERATION_REBOOT,          // p_data: NULL
    OPERATION_TRANSMIT_ON_OFF, // p_data: NULL
    OPERATION_SET_POWER_MODE,  // p_data: NULL

    // Display operations
    OPERATION_DISPLAY_IMAGE, // p_data: const uint8_t *display_data
    OPERATION_CLEAR_IMAGE,   // p_data: NULL

    // ADCS operations
    OPERATION_ADCS_DO_POINT,      // p_data: NULL
    OPERATION_ADCS_DETUMBLE_ONLY, // p_data: NULL
    OPERATION_ADCS_SET_TLE,       // p_data: const adcs_tle_t *tle
    OPERATION_ADCS_SET_UTC,       // data: uint32_t unix_time

    // Camera Operations
    OPERATION_TAKE_PHOTO, // unused: TAKE_PHOTO sets the student capture override (see uplink_commands.c)

    // ADCS Operations
    OPERATION_SET_KEPLER_COEFF,   // unused: ADCS propagates a TLE with SGP4, so uplink_commands.c drops SET_KEPLER_COEFF
    OPERATION_SET_UNIX_TIME,      // unused: the UHF task and SET_UNIX_TIME send OPERATION_ADCS_SET_UTC
    OPERATION_SET_ADCS_OP_MODE,   // unused: SET_ADCS_OP_MODE sends OPERATION_ADCS_DO_POINT / OPERATION_ADCS_DETUMBLE_ONLY
    OPERATION_ADCS_UPDATE_PARAMS, // No data: the uplinked TLE waits in the ADCS task (see adcs_uplink_tle())
    OPERATION_ADCS_SET_CONFIG,    // CMD_DATA_ADCS_UPLINK: uplink_adcs_config_t's wire bytes, decoded by the ADCS task
    OPERATION_ADCS_OVERRIDE,      // CMD_DATA_ADCS_UPLINK: uplink_adcs_override_t's wire bytes, decoded by the ADCS task

    // CFDP Operations
    OPERATION_CFDP_PUT, // data: cfdp_put_t cfdp_put. Cancels and timeouts are task notifications (see cfdp_task.h)

    // State machine operations
    OPERATION_UPDATE_STATE_INPUTS,

    // TESTING
    TEST_OP, // p_data: char message[]

    // Camera operations (append to preserve existing operation values)
    OPERATION_CAMERA_CAPTURE, // No command data; capture a JPEG and stream it on RTT channel 2

    // Display operations (append to preserve existing operation values)
    OPERATION_DISPLAY_INIT, // p_data: NULL

    // Perovskite operations (append to preserve existing operation values)
    OPERATION_PEROVSKITE_SWEEP, // p_data: NULL

    // Display operations (append to preserve existing operation values)
    OPERATION_DISPLAY_STORED_IMAGE, // p_data: NULL; the image saved in MRAM, or IMAGE_BUFFER_PVDX if there is none
    // Reflash operations (append to preserve existing operation values)
    OPERATION_REFLASH_CHECK, // No command data; check and repair bootloader slots
} operation_t;

// An enum to represent the different log levels that functions can use
typedef enum {
    DEBUG = 0,
    INFO,
    EVENT,
    WARNING,
} log_level_t;

// Enum to represent type of task for state diagram.
typedef enum {
    OS = 0,
    SENSOR,
    ACTUATOR,
    TESTING,
} task_type_t;

/*
 * An enum to represent the ID/tag for each hardware device
 */

#define NUM_DEVICES 12 // This **must** be updated to reflect the number of enums
typedef enum {
    MAGNETOMETER_ID = 0,
    PHOTODIODE_ID = 1,
    GYROSCOPE_ID = 2,
    MRAM_ID = 3,
    MAGNETORQUERS_ID = 4,
    SBAND_ID = 5,
    UHF_ID = 6,
    EPS_ID = 7,
    DISPLAY_ID = 8,
    CAMERA_ID = 9,
    PEROVSKITE_ID = 10, // perovskite measurement board (PMB)
    THERMISTOR_ID = 11, // four NTC thermistors + two heater enables
} device_id_t;

/* ---------- MISCELLANEOUS TASK TYPES ---------- */

// A task-initialisation function; takes in nothing and returns a queue handle.
typedef QueueHandle_t (*init_function)(void);

/* ---------- STRUCTS ---------- */

// integer and float 3d vector types.
typedef struct {
    int32_t x;
    int32_t y;
    int32_t z;
} int32_3d_t;

typedef struct {
    float x;
    float y;
    float z;
} float_3d_t;

// A struct defining a task's lifecycle in the PVDXos RTOS
typedef struct {
    const char *const name;             // Name of the task
    bool enabled;                       // Whether the task is enabled
    TaskHandle_t handle;                // FreeRTOS handle to the task
    QueueHandle_t command_queue;        // Command queue associated with the task
    const init_function init;           // Initialisation function to call before task entry point
    const TaskFunction_t function;      // Main entry point for the task
    const uint32_t stack_size;          // Size of the stack in words (multiply by 4 to get bytes)
    StackType_t *const stack_buffer;    // Buffer for the stack
    void *pvParameters;                 // Parameters to pass to the task's main function
    UBaseType_t priority;               // Priority of the task in the RTOS scheduler
    StaticTask_t *const task_tcb;       // Task control block
    const uint32_t watchdog_timeout_ms; // How frequently the task should check in with the watchdog (in milliseconds)
    uint32_t last_checkin_time_ticks;   // Last time the task checked in with the watchdog
    bool has_registered;                // Whether the task is being monitored by the watchdog (initialized to NULL)
    const task_type_t task_type;        // Whether the task is OS-integrity, a sensor, or an actuator
    bool (*prepare_suspend)(void);      // Optional safe-point handshake; called without the task list mutex
    void (*prepare_resume)(void);       // Optional nonblocking hook; called before the task is resumed
} pvdx_task_t;

typedef struct adcs_tle adcs_tle_t;
typedef struct input_update_data input_update_data_t;

// Files a CFDP put can send. Each is read straight out of its MRAM region while it's sent, since it may not fit in RAM
typedef enum {
    CFDP_FILE_IMAGE = 0,  // The JPEG capture_mram() last saved to MRAM_REGION_CAMERA
    CFDP_FILE_PEROVSKITE, // The perovskite_sweep_t saved in MRAM_REGION_PEROVSKITE slot `index`
} cfdp_file_t;

// A CFDP put request. It's stored in the command, so the sender doesn't have to keep it alive. The file's size is found
// from MRAM when the put starts, and the file must not be overwritten in MRAM until the transfer finishes
typedef struct {
    uint8_t file;   // cfdp_file_t
    uint8_t index;  // CFDP_FILE_PEROVSKITE: slot of the sweep (0 to PEROVSKITE_SLOT_COUNT - 1). Unused otherwise
    uint8_t stream; // radio_stream_t
} cfdp_put_t;

typedef union command_data {
    const adcs_tle_t *adcs_tle;
    uint32_t unix_time;
    const uint8_t *display_data;
    TaskHandle_t *task_handle;
    pvdx_task_t *pvdx_task;
    cfdp_put_t cfdp_put;
    input_update_data_t *state_input_update_data;
    uint32_t timestamp;
    uint8_t adcs_uplink[8]; // An uplinked ADCS command's data, copied (see uplink_commands.c)
} command_data_t;

typedef enum {
    CMD_DATA_NONE = 0,
    CMD_DATA_ADCS_TLE,
    CMD_DATA_UNIX_TIME,
    CMD_DATA_DISPLAY,
    CMD_DATA_TASK_HANDLE,
    CMD_DATA_PVDX_TASK,
    CMD_CFDP_PUT,
    CMD_STATE_INPUT_UPDATE,
    CMD_DATA_TIMESTAMP,
    CMD_DATA_ADCS_UPLINK,
} command_data_type_t;

// A struct to represent a command that OS tasks can execute
typedef struct {
    pvdx_task_t *target;           // The target task for the command
    command_data_t data;           // Union containing a pointer to the data needed for the operation
    command_data_type_t data_type; // Tag indicating the type of data help
    operation_t operation;         // The operation to perform
    status_t result;               // Ttatus indicating result of the operation
} command_t;

/* ---------- BUILD CONSTANTS ---------- */

// Defines for printing out the build version
#if defined(UNITTEST)
    #define BUILD_TYPE "Unit Test Build"
#elif defined(DEVBUILD)
    #define BUILD_TYPE "Development Build"
#elif defined(RELEASE)
    #define BUILD_TYPE "Release Build"
#endif

// Define build date
#define BUILD_DATE __DATE__

// Define build timame
#define BUILD_TIME __TIME__

// IDE-only defines so that the IDE doesn't throw a billion errors for unavailable defines
#if !defined(DEVBUILD) && !defined(UNITTEST) && !defined(RELEASE) // No build flags set so it must be IDE
    #define BUILD_TYPE "<Resolved During Compilation>"
    #define GIT_BRANCH_NAME "<Resolved During Compilation>"
    #define GIT_COMMIT_HASH "<Resolved During Compilation>"
    #define DEVBUILD
    #error "IDE-only defines ran during a build! This should never happen!"
#endif

#endif // GLOBALS_H
