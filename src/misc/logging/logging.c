/**
 * logging.c
 *
 * Logging functions for PVDXos. These functions allow for different log levels to be printed to the terminal
 * which can be filtered out based on the desired verbosity of the output.
 *
 * Created: February 25, 2024
 * Authors: Oren Kohavi, Guo Ma, Siddharta Laloux, Yi Liu
 */

#include "logging.h"

#include <stdarg.h>
#include <stdlib.h>

#include <stdbool.h>

#include "FreeRTOS.h"
#include "SEGGER_RTT.h"
#include "os_delay.h"
#include "task.h"
#include "watchdog_task.h"

// Macros for debugging functions so that file and line number info can be included

log_level_t LOG_LEVEL = DEFAULT_LOG_LEVEL;
uint8_t SEGGER_RTT_LOG_BUFFER[SEGGER_RTT_LOG_BUFFER_SIZE];

// SEGGER_RTT_vprintf() sends a message in SEGGER_RTT_PRINTF_BUFFER_SIZE chunks, each its own locked write, so a task
// switch between chunks put another task's message in the middle of a long one. Every message goes out with the
// scheduler suspended instead (interrupts still run; RTT is in skip mode, so a write never waits). Not from an
// interrupt handler or before the scheduler starts, where there is no other task to interleave with (and where
// xTaskResumeAll() would leave interrupts masked).
static bool scheduler_started = false;

void logging_scheduler_starting(void) {
    scheduler_started = true;
}

static void log_vprintf(const char *string, va_list *args) {
    uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    const bool suspend = ipsr == 0 && scheduler_started;
    if (suspend) {
        vTaskSuspendAll();
    }
    SEGGER_RTT_vprintf(LOGGING_RTT_OUTPUT_CHANNEL, string, args);
    if (suspend) {
        (void)xTaskResumeAll();
    }
}

// The last fatal's format string (in flash, so still valid after the reset in the same build) and its first arguments, in
// backup RAM, which no startup code clears: the next boot prints it (logging_report_last_fatal()). A fatal's own log line
// can be lost, since RTT drops what doesn't fit in its buffer and the reset follows (2026-12-22: a watchdog reset with no
// FATAL line). An argument a format doesn't use is never read back
#define LAST_FATAL_MAGIC 0xFA7A1ED0u
#define LAST_FATAL_ARGS 6
typedef struct {
    uint32_t magic;
    const char *fmt;
    uint32_t args[LAST_FATAL_ARGS];
} last_fatal_t;
__attribute__((section(".bkupram"))) static last_fatal_t last_fatal;

static void record_last_fatal(const char *string, va_list *args) {
    va_list copy;
    va_copy(copy, *args);
    last_fatal.fmt = string;
    for (int i = 0; i < LAST_FATAL_ARGS; i++) {
        last_fatal.args[i] = va_arg(copy, uint32_t);
    }
    va_end(copy);
    last_fatal.magic = LAST_FATAL_MAGIC;
}

void logging_report_last_fatal(void) {
    if (last_fatal.magic != LAST_FATAL_MAGIC) {
        return;
    }
    last_fatal.magic = 0;
    warning_impl("Boot: the last boot ended in this fatal:\n");
    const uint32_t *a = last_fatal.args;
    SEGGER_RTT_printf(LOGGING_RTT_OUTPUT_CHANNEL, last_fatal.fmt, a[0], a[1], a[2], a[3], a[4], a[5]);
}

void fatal_impl(const char *string, ...) {
    // No log level checking here, since fatal should always be printed
    va_list args;
    va_start(args, string);
    record_last_fatal(string, &args);
    log_vprintf(string, &args);

    // To make sure that the message is printed before the watchdog resets the system, print a few more.
    warning_impl("FATAL ERROR OCCURRED! RESTARTING SYSTEM...\n");
    warning_impl("FATAL ERROR OCCURRED! RESTARTING SYSTEM...\n");
    warning_impl("FATAL ERROR OCCURRED! RESTARTING SYSTEM...\n");
    os_delay_ms(1000); // Wait for the message to be printed

    // Force reboot
    kick_watchdog();

    // This line should never be reached, but we include it to adhere to the va_list contract
    va_end(args);
}

void fatal_no_log_impl(void) {
    // Force reboot
    kick_watchdog();
}

void warning_impl(const char *string, ...) {
    // No log level checking here, since warning should always be printed
    va_list args;
    va_start(args, string);
    log_vprintf(string, &args);

    va_end(args);
}

void event_impl(const char *string, ...) {
    // Check if the log level is high enough to print this message
    if (EVENT < LOG_LEVEL) {
        return;
    }
    va_list args;
    va_start(args, string);
    log_vprintf(string, &args);
    va_end(args);
}

void info_impl(char *string, ...) {
    // Check if the log level is high enough to print this message
    if (INFO < LOG_LEVEL) {
        return;
    }
    va_list args;
    va_start(args, string);
    log_vprintf(string, &args);
    va_end(args);
}

void debug_impl(const char *string, ...) {
    // Check if the log level is high enough to print this message
    if (DEBUG < LOG_LEVEL) {
        return;
    }
    va_list args;
    va_start(args, string);
    log_vprintf(string, &args);
    va_end(args);
}

void set_log_level(log_level_t level) {
    LOG_LEVEL = level;
}

log_level_t get_log_level() {
    return LOG_LEVEL;
}
