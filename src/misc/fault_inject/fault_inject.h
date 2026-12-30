#ifndef FAULT_INJECT_H
#define FAULT_INJECT_H

/**
 * fault_inject.h
 *
 * Driver fault injection for the bench: a build flag makes a driver misbehave at random, so flatsat-hil can check that
 * PVDXos copes (hil/tests/test_driver_faults.py). Dev and test builds only: src/Makefile refuses these flags for a
 * release build, and this header (compiled into every build through fault_inject.c) refuses them without DEVBUILD.
 *
 *   make dev FAULT_GYRO=<n> FAULT_MAGNETOMETER=<n> FAULT_MRAM=<n> FAULT_CAMERA=<n>
 *
 * Any subset. Each makes that driver misbehave on about 1 in n of its bus operations, in a way picked at random each
 * time from the ones that driver can show (below). Every injection is logged as a warning starting "fault_inject:", and
 * the boot logs which drivers are faulted and the random seed. Optional:
 *   FAULT_SEED=<n>       a fixed seed instead of one from the TRNG (the task interleaving still varies between runs)
 *   FAULT_MRAM_CHIP=<c>  only MRAM chip c (1-3) misbehaves, as one chip going bad; default any chip
 *
 * The kinds:
 *   FAIL   the operation reports an error (for MRAM the driver then marks the chip failed until the next boot)
 *   FLIP   one random bit of the data read (or, for an MRAM write, written) is flipped, and nothing says so
 *   STUCK  a read returns the previous read's data again
 *   ZEROS  a read returns all zeros (a dead or unpowered device)
 *   ONES   a read returns all ones (MISO or SDA floating high)
 *   DELAY  the operation stalls 1-100 ms first, holding whatever bus and mutex it holds
 *   DROP   a write reports success but nothing reaches the device
 *   SHORT  a stream read ends early (camera FIFO: a truncated image)
 *
 * Per driver: gyro (each SPI frame) FAIL FLIP STUCK ZEROS ONES DELAY; magnetometer (each register read or write) reads
 * FAIL FLIP STUCK ZEROS ONES DELAY, writes FAIL DROP DELAY; MRAM (each read or write of one chip) reads FAIL FLIP ZEROS
 * DELAY, writes FAIL FLIP DROP DELAY; camera (each I2C or SPI register access, each FIFO chunk) register reads FAIL FLIP
 * ZEROS ONES DELAY, register writes FAIL DROP DELAY, FIFO FLIP ZEROS SHORT DELAY.
 *
 * An MRAM FLIP or DROP on a write leaves wrong data in MRAM after the run (records are CRC-checked, so a bad copy is
 * rejected and another chip's used). Wipe the burn record before flight anyway (README "Before flight").
 *
 * Created: December 27, 2026
 * Authors: PVDX
 */

#if defined(FAULT_GYRO) || defined(FAULT_MAGNETOMETER) || defined(FAULT_MRAM) || defined(FAULT_CAMERA)
#define FAULT_INJECT
#if defined(RELEASE) || !defined(DEVBUILD)
#error "Driver fault injection (FAULT_GYRO, FAULT_MAGNETOMETER, FAULT_MRAM, FAULT_CAMERA) is for dev and test builds only"
#endif
#endif

#ifdef FAULT_INJECT

#include <stddef.h>
#include <stdint.h>

typedef enum {
    FAULT_NONE = 0,
    FAULT_FAIL,
    FAULT_FLIP,
    FAULT_STUCK,
    FAULT_ZEROS,
    FAULT_ONES,
    FAULT_DELAY,
    FAULT_DROP,
    FAULT_SHORT,
} fault_kind_t;

#define FAULT_BIT(kind) (1u << (kind))

// The kind sets each injection site picks from (see the header comment)
#define FAULT_READ_KINDS (FAULT_BIT(FAULT_FAIL) | FAULT_BIT(FAULT_FLIP) | FAULT_BIT(FAULT_STUCK) | FAULT_BIT(FAULT_ZEROS) | \
                          FAULT_BIT(FAULT_ONES) | FAULT_BIT(FAULT_DELAY))
#define FAULT_WRITE_KINDS (FAULT_BIT(FAULT_FAIL) | FAULT_BIT(FAULT_DROP) | FAULT_BIT(FAULT_DELAY))

/**
 * \brief Seeds the random numbers and logs which drivers are faulted. Called once by main.c, after the build banner.
 */
void fault_inject_init(void);

/**
 * \brief Decides whether one bus operation of `device` misbehaves (about once in `one_in` calls) and how.
 *
 * Picks one of `kinds` (FAULT_BIT()s) and logs it. Kinds that only change the data or the timing are done here:
 * FLIP, ZEROS and ONES on `data` (`len` bytes), STUCK by copying `previous` (`len` bytes; with no previous it's a
 * FLIP), DELAY by stalling. FAIL, DROP and SHORT are left to the caller, which knows what they mean for its device.
 *
 * \returns the kind picked, FAULT_NONE most of the time
 */
fault_kind_t fault_inject(const char *device, uint32_t one_in, uint32_t kinds, uint8_t *data, size_t len, const uint8_t *previous);

#endif // FAULT_INJECT

#endif // FAULT_INJECT_H
