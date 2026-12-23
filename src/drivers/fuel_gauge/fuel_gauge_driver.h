#ifndef FUEL_GAUGE_DRIVER_H
#define FUEL_GAUGE_DRIVER_H

/**
 * fuel_gauge_driver.h
 *
 * Driver for the battery fuel-gauge subsystem: four Maxim MAX17205G+ ModelGauge-m5
 * fuel gauges (one per 2S battery pack), each on its own downstream channel of a
 * TI TCA9546A 4-channel I2C mux. Because the mux isolates the gauges, all four share
 * the same I2C address; firmware selects one channel at a time. A single active-low
 * ALRT line is shared by all four gauges, so an alert requires scanning all four.
 *
 * Bus: the mux + gauges live on the I2C_SENSORS descriptor (SERCOM6 on this branch),
 * shared with the Arducam (0x30), an INA226 (0x40) and an MCP23017 (0x20). The MAX
 * addresses (0x36/0x0B) are only visible while a mux channel is open; this driver
 * closes all channels when done so nothing downstream shadows the bus. See the plan
 * (I2C address map) for the full collision analysis.
 */

#include "stdint.h"
#include "globals.h"
#include "atmel_start.h"
#include "logging.h"
#include "string.h"

// ---- Bus / device addresses (7-bit) ----
#define FG_MUX_ADDR     0x70       // TCA9546A (A2:A0 = 000)
#define FG_MAX_ADDR_LOW 0x36       // MAX17205 m5 page: regs 0x000-0x0FF
#define FG_MAX_ADDR_HIGH 0x0B      // MAX17205 SBS/NV page: regs 0x100-0x1FF

// ---- TCA9546A channel-select control byte (bits [3:0] enable channels 0-3) ----
#define FG_MUX_CH_NONE 0x00
#define FG_MUX_CH(n)   (1u << (n)) // channel 0..3

// Build with -DFG_MUX_ONLY_TEST=1 to test only the mux control register, without gauge reads.
#ifndef FG_MUX_ONLY_TEST
#define FG_MUX_ONLY_TEST 0
#endif

#ifndef FG_MUX_GAUGE_TEST
#define FG_MUX_GAUGE_TEST 0
#endif

#define FG_NUM_PACKS 4

// ---- MAX17205 register addresses (12-bit memory map; page picked by driver) ----
#define MAX17205_REG_STATUS     0x000 // alert/fault flags
#define MAX17205_REG_REPSOC     0x006 // reported state of charge (1/256 %)
#define MAX17205_REG_TEMP       0x008 // temperature (1/256 degC, signed)
#define MAX17205_REG_VCELL      0x009 // per-cell voltage (78.125 uV/LSB)
#define MAX17205_REG_CURRENT    0x00A // current (1.5625 uV / Rsense per LSB, signed)
#define MAX17205_REG_FULLSOCTHR 0x013 // end-of-charge SOC threshold
#define MAX17205_REG_DESIGNCAP  0x018 // design capacity
#define MAX17205_REG_ICHGTERM   0x01E // end-of-charge current
#define MAX17205_REG_DEVNAME    0x021 // device type / firmware identity
#define MAX17205_REG_VEMPTY     0x03A // empty and recovery voltages
#define MAX17205_REG_FSTAT      0x03D // fuel gauge status (DNR)
#define MAX17205_REG_CONFIG2    0x0BB // POR_CMD: fuel gauge reset
#define MAX17205_REG_PACKCFG    0x0BD // active pack config (NCELLS field)
#define MAX17205_REG_CELL2      0x0D7 // cell 2 voltage (78.125 uV/LSB)
#define MAX17205_REG_CELL1      0x0D8 // cell 1 voltage (78.125 uV/LSB)
#define MAX17205_REG_BATT       0x0DA // total pack voltage (1.25 mV/LSB)
// Shadow RAM (0x180-0x1DF): the values the gauge applies at a reset, recalled from its nonvolatile memory at power-up
#define MAX17205_REG_NICHGTERM   0x19C
#define MAX17205_REG_NVEMPTY     0x19E
#define MAX17205_REG_NFULLCAPNOM 0x1A5 // the gauge backs its learned full capacity up here
#define MAX17205_REG_NDESIGNCAP  0x1B3
#define MAX17205_REG_NPACKCFG    0x1B5
#define MAX17205_REG_NNVCFG0     0x1B8 // which registers are restored from shadow RAM at a reset
#define MAX17205_REG_NNVCFG1     0x1B9
#define MAX17205_REG_NFULLSOCTHR 0x1C6
#define MAX17205_REG_NRSENSE     0x1CF // sense resistor, for the host (10 uOhm per LSB)

#define MAX17205_STATUS_POR      0x0002 // set when the gauge resets; PVDXos clears it
#define MAX17205_FSTAT_DNR       0x0001 // data not ready: outputs not yet computed since a reset
#define MAX17205_CONFIG2_POR_CMD 0x0001 // restarts the fuel gauge with the shadow RAM values, writing no NV memory
#define MAX17205_TPOR_MS         10     // tPOR: a reset takes effect within this
#define MAX17205_DNR_TIMEOUT_MS  2000   // DNR clears within 1.845 s of a reset

// Cell-voltage LSB (VCell/Cell1/Cell2): 78.125 uV per bit.
#define MAX17205_CELL_LSB_V 78.125e-6f

// Sense resistor (ohms): R_SENSE1-4 on the EPS board (PVDXdevref boards/eps/)
#ifndef FG_RSENSE_OHMS
    #define FG_RSENSE_OHMS 0.010f
#endif

// ---- Gauge configuration ----
// Written to each gauge's shadow RAM at boot when it doesn't already hold it (init_fuel_gauges). From the EPS_V1
// schematic, the MP2672A datasheet and the cells' datasheet (PVDXdevref boards/eps/, battery-cell/Tenergy-30005-0-18650).
#define FG_CELL_CAPACITY_MAH 2600.0f // Tenergy 30005-0, nominal (2500 mAh minimum)
// The MP2672A ends a 2 A charge (R_ISET 6 kOhm) at 11% of it, 176-308 mA across parts. The gauge only sees the end of
// charge between 0.125x and 1.25x this, so 250 mA covers that whole range.
#define FG_CHG_TERM_A 0.25f
// Empty at 3.2 V per cell: 0.2 V above the EPS's 3.0 V floor, since the gauge measures only the whole pack, and one
// cell can be lower than the other. Empty detection clears again above the recovery voltage.
#define FG_EMPTY_CELL_V    3.2f
#define FG_RECOVERY_CELL_V 3.6f
// NCELLS = 2; BtEn: VBATT only (CELL1, CELL2, CELLX, AIN1 and AIN2 are grounded on the EPS); TdEn: die temperature (THRM
// is unconnected); BALCFG = 0: no balancing by the gauge (the MP2672A balances). This is also the factory default.
#define FG_PACKCFG 0x0A02
#define FG_FULLSOCTHR 0x5005 // 80%, the datasheet's value with the EZ (uncharacterized) model; bits 2:0 are fixed 101
#define FG_NNVCFG0_BITS 0x00B0 // enICT | enVE | enDC: restore IChgTerm, VEmpty and DesignCap from shadow RAM
#define FG_NNVCFG1_BITS 0x2000 // enFTh: restore FullSOCThr from shadow RAM

// Plausible readings. A read that I2C carries without error can still be wrong (plain register reads have no
// checksum, so a bit flipped on the bus goes unnoticed): a reading outside these is treated as a failed read.
#define FG_SOC_MIN_PCT 0.0f
#define FG_SOC_MAX_PCT 100.0f
#define FG_PACK_V_MIN 4.2f      // The MAX17205 needs VBATT >= 4.2 V to run at all (datasheet electrical characteristics)
#define FG_PACK_V_MAX 9.0f      // 2 Li-ion cells in series; the MP2672A charger regulates to 8.8 V at most
#define FG_CURRENT_MAX_A 4.0f   // |current|: twice the MP2672A's 2 A maximum charge current
#define FG_TEMP_MIN_C (-40.0f)  // The MAX17205's operating range
#define FG_TEMP_MAX_C 85.0f

// What a pack reads while the fuel gauges are disabled (failed their device check): a full 2S pack at room temperature,
// so a dead gauge never forces the satellite into low power
#define FG_DISABLED_SOC_PCT 100.0f
#define FG_DISABLED_PACK_V  8.4f
#define FG_DISABLED_TEMP_C  20.0f

// Decoded per-pack telemetry.
typedef struct {
    float soc_pct;      // state of charge, %
    float pack_voltage; // total pack voltage, V
    float current_a;    // current, A (depends on FG_RSENSE_OHMS)
    float temp_c;       // temperature, degC
    bool valid;         // false if any telemetry register could not be read, or a value is out of range
} fg_reading_t;

#if FG_MUX_ONLY_TEST
// Verifies all-off and each single-channel control value, then restores all-off.
status_t fg_mux_self_test(void);
#endif

#if FG_MUX_GAUGE_TEST
// Reads only the selected downstream gauge, then verifies all mux channels are off.
status_t fg_mux_gauge_test(uint8_t channel, fg_reading_t *out, uint16_t *devname, uint16_t *status);
#endif

status_t init_fuel_gauges(void);
status_t fg_read_pack(uint8_t channel, fg_reading_t *out);
status_t fg_read_all(fg_reading_t out[FG_NUM_PACKS]);
bool fg_alrt_asserted(void);
void fg_scan_alerts(void);

// Selects `channel`, reads one 16-bit register from that gauge, then closes the mux.
// Useful for probing arbitrary registers (DevName, per-cell voltages) and bring-up debug.
status_t fg_read_raw(uint8_t channel, uint16_t reg, uint16_t *out);

// Whether the mux answered its last channel select. When it didn't, no gauge can be reached until it does.
bool fg_mux_reachable(void);

// Bring-up diagnostic: probes the mux and the gauge addresses. A gauge only ACKs at
// 0x36/0x0B while its mux channel is open.
void fg_i2c_scan(void);

#endif // FUEL_GAUGE_DRIVER_H
