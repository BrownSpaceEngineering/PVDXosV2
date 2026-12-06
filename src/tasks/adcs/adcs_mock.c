/**
 * adcs_mock.c
 *
 * Hardware-in-the-loop-free test of the ADCS integration, built with `make dev PLANT_SIM=1`. The adcs-c truth plant
 * (orbit, attitude dynamics, sensor noise, magnetorquers) stands in for the real sensors and coils, so the ADCS task
 * runs its normal control path (commands, TLE handling, `adcs_compute_currents()`, telemetry, state machine inputs)
 * under the scheduler, and its pointing is scored against the plant's truth over RTT.
 *
 * Created: November 8, 2026
 * Authors: Zach Mahan
 */

#ifdef PLANT_SIM

    #include <math.h>
    #include <string.h>

    #include "globals.h"
    #include "libraries/adcs/include/body.h"
    #include "libraries/adcs/include/plant.h"
    #include "libraries/adcs/include/plant_args.h"
    #include "libraries/cmd_dispatcher/cmd_dispatcher.h"
    #include "logging.h"
    #include "tasks/adcs/adcs_task.h"

    #define MOCK_PI 3.14159265358979323846
    #define MOCK_RAD_TO_DEG (180.0 / MOCK_PI)
    #define MOCK_EARTH_MU_KM3_S2 398600.8

    /* ---------- SCENARIOS: uncomment ONE (or none for the fixed Simulink case further down) ---------- */
    // Each is a set of adcs-c plant_sim key=value settings (see adcs-c tools/plant_sim.c for every key). The same string
    // runs on the laptop: build/adcs-plant-sim-fsw <the string>  (so board and laptop can be compared). Orbit for all:
    // ISS-like 51.6 deg, 450 km. Faults marked "while pointing" start once the satellite has pointed for 30 min in a
    // row (arm_after_point_s), and their times count from then. Instead of editing this file, a scenario can also be
    // picked at build time:  make dev PLANT_SIM=1 MOCK_DEFS=-DMOCK_SCENARIO_KICK
    // At the end of the run the board logs "MOCK_DONE ..." (pointing score, hand-off time, step time) every few seconds.

    // #define MOCK_SCENARIO_NOMINAL            // 5 deg/s tip-off, nominal noise: detumble, hand off, point
    // #define MOCK_SCENARIO_HIGH_TIPOFF        // 30 deg/s tip-off (the top of the assumed range)
    // #define MOCK_SCENARIO_WORST_NOISE        // every sensor / actuator error at its worst-case value
    // #define MOCK_SCENARIO_COIL_REVERSED      // X coil wired backwards from launch: B-dot spins up, spin-up flag
    // #define MOCK_SCENARIO_COIL_OPEN          // Y coil dead, while pointing: points on two coils
    // #define MOCK_SCENARIO_MAG_DEAD           // magnetometer reads nothing for 30 min, while pointing
    // #define MOCK_SCENARIO_GYRO_DEAD          // gyro reads nothing for 30 min, while pointing
    // #define MOCK_SCENARIO_PD_DEAD            // 6 photodiodes dead from launch
    // #define MOCK_SCENARIO_KICK               // 11 deg/s tumble kick, while pointing: re-detumble, re-acquire
    // #define MOCK_SCENARIO_GYRO_BIAS_STEP     // gyro bias jumps by ~6 mrad/s, while pointing
    // #define MOCK_SCENARIO_MAG_BIAS_STEP      // magnetometer hard iron jumps by ~2.7 uT, while pointing
    // #define MOCK_SCENARIO_DETUMBLE_CMD       // ground detumble-only command for 10 min, while pointing
    // #define MOCK_SCENARIO_TIME_INVALID       // clock unreadable for 20 min, while pointing
    // #define MOCK_SCENARIO_BAD_TLE            // an uplinked TLE with its epoch 200 days off (must be rejected)

    #define MOCK_ORBIT_BASE "inc_deg=51.6 alt_km=450 seed=1 "
    #define MOCK_WHILE_POINTING "arm_after_point_s=1800 "
    #if defined(MOCK_SCENARIO_NOMINAL)
        #define MOCK_ARGS MOCK_ORBIT_BASE "orbits=6 w0=5"
    #elif defined(MOCK_SCENARIO_HIGH_TIPOFF)
        #define MOCK_ARGS MOCK_ORBIT_BASE "orbits=6 w0=30"
    #elif defined(MOCK_SCENARIO_WORST_NOISE)
        #define MOCK_ARGS MOCK_ORBIT_BASE "orbits=6 w0=5 worst=1"
    #elif defined(MOCK_SCENARIO_COIL_REVERSED)
        #define MOCK_ARGS MOCK_ORBIT_BASE "orbits=4 w0=5 coil_fault_t=0 coil_gain=-1,1,1"
    #elif defined(MOCK_SCENARIO_COIL_OPEN)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 coil_fault_t=0 coil_gain=1,0,1"
    #elif defined(MOCK_SCENARIO_MAG_DEAD)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 mag_dead_t0=0 mag_dead_t1=1800"
    #elif defined(MOCK_SCENARIO_GYRO_DEAD)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 gyro_dead_t0=0 gyro_dead_t1=1800"
    #elif defined(MOCK_SCENARIO_PD_DEAD)
        #define MOCK_ARGS MOCK_ORBIT_BASE "orbits=6 w0=5 pd_dead_mask=0x3F"
    #elif defined(MOCK_SCENARIO_KICK)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 kick_t=0 kick_dw=0.2,0,0"
    #elif defined(MOCK_SCENARIO_GYRO_BIAS_STEP)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 gyro_bias_step_t=0 gyro_bias_step=0.005,-0.003,0.002"
    #elif defined(MOCK_SCENARIO_MAG_BIAS_STEP)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 mag_bias_step_t=0 mag_bias_step=2e-6,-1e-6,1.5e-6"
    #elif defined(MOCK_SCENARIO_DETUMBLE_CMD)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 detumble_only_t0=0 detumble_only_t1=600"
    #elif defined(MOCK_SCENARIO_TIME_INVALID)
        #define MOCK_ARGS MOCK_ORBIT_BASE MOCK_WHILE_POINTING "orbits=6 w0=5 time_invalid_t0=0 time_invalid_t1=1200"
    #elif defined(MOCK_SCENARIO_BAD_TLE)
        #define MOCK_ARGS MOCK_ORBIT_BASE "orbits=6 w0=5 uplink_days=0.1 tle_bad_t=3000 tle_bad_kind=4"
    #endif
    #if (defined(MOCK_SCENARIO_NOMINAL) + defined(MOCK_SCENARIO_HIGH_TIPOFF) + defined(MOCK_SCENARIO_WORST_NOISE) +           \
         defined(MOCK_SCENARIO_COIL_REVERSED) + defined(MOCK_SCENARIO_COIL_OPEN) + defined(MOCK_SCENARIO_MAG_DEAD) +          \
         defined(MOCK_SCENARIO_GYRO_DEAD) + defined(MOCK_SCENARIO_PD_DEAD) + defined(MOCK_SCENARIO_KICK) +                    \
         defined(MOCK_SCENARIO_GYRO_BIAS_STEP) + defined(MOCK_SCENARIO_MAG_BIAS_STEP) + defined(MOCK_SCENARIO_DETUMBLE_CMD) + \
         defined(MOCK_SCENARIO_TIME_INVALID) + defined(MOCK_SCENARIO_BAD_TLE)) > 1
        #error "adcs_mock.c: uncomment only ONE MOCK_SCENARIO_*"
    #endif

    // A Monte Carlo run on the board (adcs-c tools/pvdxos/board_run.py): the script writes adcs_mock_args.h, which
    // defines MOCK_ARGS, the run's plant settings as adcs-c plant_sim key=value pairs (the same string the laptop sims
    // get for that run, parsed by the same adcs-c plant_args.c), and builds with MOCK_DEFS=-DMOCK_ARGS_FILE.
    #ifdef MOCK_ARGS_FILE
        #ifdef MOCK_ARGS
            #error "adcs_mock.c: a MOCK_SCENARIO_* is uncommented, but board_run.py supplies its own run: comment it out"
        #endif
        #include "tasks/adcs/adcs_mock_args.h"
    #endif
    #define MOCK_MAX_ARGS 96

    // Every MOCK_* setting below can be overridden at build time, e.g.
    //   make dev PLANT_SIM=1 MOCK_DEFS="-DMOCK_SEED=7u -DMOCK_INC_DEG=51.6 -DMOCK_RUN_ORBITS=6"
    // which is how adcs-c tools/pvdxos/board_run.py runs one Monte Carlo case per flash.

    // Initial orbit (the Simulink asbCubeSat harness's: a = 7021 km, e = 1e-5, i = 60 deg, RAAN = 137 deg,
    // argp = 349.1886 deg), but at 2026-11-01 00:00 UTC, since set_utc() rejects anything before 2026
    #ifndef MOCK_SEMI_MAJOR_AXIS_KM
        #define MOCK_SEMI_MAJOR_AXIS_KM 7021.0
    #endif
    #ifndef MOCK_INC_DEG
        #define MOCK_INC_DEG 60.0
    #endif
    #define MOCK_EPOCH_JD 2461345.5

    // Initial tumble, in deg/s about [1, -1, 1] / sqrt(3), so B-dot has something to detumble before pointing
    #ifndef MOCK_INITIAL_RATE_DEG_S
        #define MOCK_INITIAL_RATE_DEG_S 1.0
    #endif
    #ifndef MOCK_SEED
        #define MOCK_SEED 1u
    #endif

    // Run length in orbits. After it, the plant stops and the "MOCK_DONE" score line is logged every few seconds
    // (repeated because RTT drops lines when its buffer is full). 0 = run forever, as before.
    #ifndef MOCK_RUN_ORBITS
        #define MOCK_RUN_ORBITS 0.0
    #endif

    // Pointing requirement for the availability score (deg), as plant_sim's avail15
    #define MOCK_POINT_LIMIT_DEG 15.0
    // p95 histogram: 0.25 deg bins up to 180 deg
    #define MOCK_HIST_BIN_DEG 0.25
    #define MOCK_HIST_BINS 720
    #define MOCK_DONE_LOG_PERIOD_TICKS 50

    // How many plant ticks (PLANT_DT each) between summary logs
    #define MOCK_LOG_PERIOD_TICKS 10

// The plant's truth state; only touched by the ADCS task
static plant_t plant;
static plant_body_inputs_t inputs;
static bool plant_ready = false;

// Only read when the ADCS task executes the set TLE command, a tick after it's enqueued. Uplinks are a day apart in
// simulated time, so it's never overwritten before then.
static adcs_tle_t uplinked_tle;

static uint32_t tick = 0;
static uint32_t uplinks = 0;
static uint32_t pointing_ticks = 0;

// Score, with the same definitions as adcs-c tools/plant_sim.c's SUMMARY lines: 1 Hz samples over the settled window
// (from one orbit after the first hand-off to the end); avail = fraction of samples pointing with nadir error under
// the limit; nadir_*_pt = nadir error over the samples that are pointing.
static double orbit_period_s = 0.0;
static double t_handoff_s = NAN;
static uint32_t n_settled = 0;
static uint32_t n_good = 0;
static uint32_t n_pointing = 0;
static double nadir_sum_sq = 0.0;
static double nadir_max_deg = 0.0;
static double pos_err_max_km = 0.0;
static uint32_t nadir_hist[MOCK_HIST_BINS];
static uint32_t step_ms_max = 0;
static bool run_done = false;

// The run (from MOCK_ARGS, or the fixed MOCK_* case)
static double run_orbits = MOCK_RUN_ORBITS;
static unsigned long run_seed = MOCK_SEED;
// Faults armed on pointing (plant_sim's arm_after_point_s): every fault time is relative to the moment the satellite
// has pointed for arm_after_s in a row. Until then the plant runs with no faults; deferred holds them.
static plant_config_t deferred;
static double arm_after_s = 0.0;
static double pointing_streak_s = 0.0;
static bool armed = false;
static bool last_detumble_only = false;

/* ---------- LOGGING HELPERS ---------- */

// SEGGER_RTT_printf has no %f, so values are logged as fixed point with 3 decimals, written into one of a few
// rotating buffers so that one log call can format several. Only the ADCS task logs from here.
    #define FIX3_BUFFERS 12 // log_done() formats 10 values in one call
    #define FIX3_LEN 16

static const char *fix3(const double x) {
    static char buffers[FIX3_BUFFERS][FIX3_LEN];
    static size_t next = 0;
    char *const out = buffers[next];
    next = (next + 1) % FIX3_BUFFERS;

    // NAN means "no estimate", which has to look different from a perfect 0.000
    if (isnan(x)) {
        return "nan";
    }
    if (!isfinite(x) || fabs(x) >= 1e9) {
        return x < 0.0 ? "-inf" : "inf";
    }

    unsigned long milli = (unsigned long)llround(fabs(x) * 1000.0);
    // Something like -0.0001 prints as 0.000 rather than -0.000
    const bool negative = x < 0.0 && milli > 0u;
    unsigned long whole = milli / 1000u;
    milli %= 1000u;

    // Written backwards from the end of the buffer
    char *p = out + FIX3_LEN - 1;
    *p = '\0';
    for (int i = 0; i < 3; i++) {
        *--p = (char)('0' + milli % 10u);
        milli /= 10u;
    }
    *--p = '.';
    do {
        *--p = (char)('0' + whole % 10u);
        whole /= 10u;
    } while (whole > 0u);
    if (negative) {
        *--p = '-';
    }
    return p;
}

/* ---------- SCORING ---------- */

static double angle_between_deg(const double *const a, const double *const b) {
    const double c = (a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) /
        (sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]) * sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]));
    return acos(c > 1.0 ? 1.0 : (c < -1.0 ? -1.0 : c)) * MOCK_RAD_TO_DEG;
}

// Angle between the true body +z axis and nadir, which is what body() points
static double nadir_error_deg(const plant_truth_t *const truth) {
    const double *const q = truth->q_body_to_eci;
    const double z_eci[3] = {2.0 * (q[1] * q[3] + q[0] * q[2]), 2.0 * (q[2] * q[3] - q[0] * q[1]),
                             q[0] * q[0] - q[1] * q[1] - q[2] * q[2] + q[3] * q[3]};
    const double nadir[3] = {-truth->r_eci_m[0], -truth->r_eci_m[1], -truth->r_eci_m[2]};
    return angle_between_deg(z_eci, nadir);
}

// Angle between body()'s attitude estimate and the truth, or NAN if it has no estimate
static double estimate_error_deg(const plant_truth_t *const truth) {
    float q_est[4];
    if (!body_get_attitude(q_est)) {
        return NAN;
    }
    const double *const q = truth->q_body_to_eci;
    double d = fabs(q_est[0] * q[0] + q_est[1] * q[1] + q_est[2] * q[2] + q_est[3] * q[3]) /
        sqrt(q_est[0] * q_est[0] + q_est[1] * q_est[1] + q_est[2] * q_est[2] + q_est[3] * q_est[3]);
    d = d > 1.0 ? 1.0 : d;
    return 2.0 * acos(d) * MOCK_RAD_TO_DEG;
}

// Distance between body()'s position estimate and the truth in km, or NAN if it has no estimate
static double position_error_km(const plant_truth_t *const truth) {
    float r_est[3];
    if (!body_get_position(r_est)) {
        return NAN;
    }
    const double dr[3] = {r_est[0] - truth->r_eci_m[0], r_est[1] - truth->r_eci_m[1], r_est[2] - truth->r_eci_m[2]};
    return sqrt(dr[0] * dr[0] + dr[1] * dr[1] + dr[2] * dr[2]) / 1000.0;
}

/* ---------- C LIBRARY STUBS ---------- */

    #ifdef MOCK_ARGS
// adcs-c plant_args.c reads numbers with newlib's strtod(), which links in newlib's stdio support, and that needs these
// two system calls. Nothing here ever reads or writes a file, so they're never called; they only satisfy the linker.
// PLANT_SIM scenario / Monte Carlo builds only (this file isn't compiled otherwise).
int _read(int fd, char *buf, int len);
int _write(int fd, const char *buf, int len);
int _read(int fd, char *buf, int len) {
    (void)fd;
    (void)buf;
    (void)len;
    return -1;
}
int _write(int fd, const char *buf, int len) {
    (void)fd;
    (void)buf;
    (void)len;
    return -1;
}
    #endif

/* ---------- PUBLIC FUNCTIONS ---------- */

void adcs_mock_init(void) {
    plant_config_t cfg;
    #ifdef MOCK_ARGS
    static char args[] = MOCK_ARGS;
    static const char *argv[MOCK_MAX_ARGS];
    const int argc = plant_args_split(args, argv, MOCK_MAX_ARGS);
    plant_run_opts_t opts;
    const char *bad = NULL;
    if (plant_args_parse(argc, argv, &cfg, &opts, &bad) != 0) {
        fatal("adcs mock: bad run argument %s\n", bad != NULL ? bad : "?");
    }
    if (opts.start_before_eclipse_s > 0.0 || opts.rt_mode != 0) {
        warning("adcs mock: eclipse-timed starts and retumbles aren't supported on the board, ignored\n");
    }
    orbit_period_s = plant_args_orbit_period_s(&opts);
    run_orbits = opts.orbits;
    run_seed = (unsigned long)opts.seed;
    arm_after_s = opts.arm_after_point_s;
    if (arm_after_s > 0.0) {
        deferred = cfg;
        plant_config_t off;
        plant_default_config(&off);
        cfg.faults = off.faults;
        cfg.kick_on = false;
    }
    info("adcs mock: %d plant settings, seed %lu, %s orbits, faults armed after %s s of pointing: %s\n", argc, run_seed,
         fix3(run_orbits), fix3(arm_after_s), MOCK_ARGS);
    #else
    plant_default_config(&cfg);

    // Near-circular, so the osculating elements are close enough to SGP4 mean elements to start from
    const double a = MOCK_SEMI_MAJOR_AXIS_KM;
    cfg.tle_mean[0] = (float)(sqrt(MOCK_EARTH_MU_KM3_S2 / (a * a * a)) * 86400.0 / (2.0 * MOCK_PI));
    cfg.tle_mean[1] = 1e-5f;
    cfg.tle_mean[2] = (float)(MOCK_INC_DEG / MOCK_RAD_TO_DEG);
    cfg.tle_mean[3] = (float)(137.0 / MOCK_RAD_TO_DEG);
    cfg.tle_mean[4] = (float)(349.1886 / MOCK_RAD_TO_DEG);
    cfg.tle_mean[5] = 0.0f;
    cfg.bstar = 0.0f;
    cfg.tle_epoch_jd = MOCK_EPOCH_JD;
    cfg.start_jd = MOCK_EPOCH_JD;

    const double q0[4] = {0.7071, 0.0, 0.7071, 0.0};
    memcpy(cfg.q0_body_to_eci, q0, sizeof(q0));
    for (size_t i = 0; i < 3; i++) {
        cfg.w0_body_rad_s[i] = MOCK_INITIAL_RATE_DEG_S / MOCK_RAD_TO_DEG * (i == 1 ? -1.0 : 1.0) / sqrt(3.0);
    }
    cfg.seed = MOCK_SEED;
    orbit_period_s = 2.0 * MOCK_PI * sqrt(a * a * a / MOCK_EARTH_MU_KM3_S2);

    info("adcs mock: initializing plant (a = %s km, i = %s deg, |w0| = %s deg/s, seed %u, worst case %d, run %s orbits)\n",
         fix3(MOCK_SEMI_MAJOR_AXIS_KM), fix3(MOCK_INC_DEG), fix3(MOCK_INITIAL_RATE_DEG_S), (unsigned)MOCK_SEED, cfg.worst_case,
         fix3(MOCK_RUN_ORBITS));
    #endif
    if (plant_init(&plant, &cfg) != 0) {
        fatal("adcs mock: plant_init failed (bad initial TLE?)\n");
    }
    plant_ready = true;

    // UTC goes through the real command path, so the RTC-based clock is exercised too
    command_t cmd = get_adcs_set_utc_command((uint32_t)lround((cfg.start_jd - 2440587.5) * 86400.0));
    exec_command_adcs(&cmd);
    if (cmd.result != SUCCESS) {
        warning("adcs mock: set UTC command failed: %d\n", cmd.result);
    }
    info("adcs mock: plant ready, the ADCS task now runs against simulated sensors and magnetorquers\n");
}

void adcs_mock_sense(float *const last_mag, float *const mag, float *const gyro, float *const photodiodes, float *const dt) {
    plant_sense(&plant, &inputs);

    memcpy(last_mag, inputs.last_magnetometer, sizeof(inputs.last_magnetometer));
    memcpy(mag, inputs.magnetometer, sizeof(inputs.magnetometer));
    memcpy(gyro, inputs.gyro, sizeof(inputs.gyro));
    memcpy(photodiodes, inputs.photodiodes, sizeof(inputs.photodiodes));
    // The plant integrates exactly PLANT_DT per tick however long the step really took
    *dt = inputs.dt;

    // A ground detumble-only / do-point command (the plant's detumble_only window), through the ADCS command queue
    if (inputs.detumble_only != last_detumble_only) {
        command_t mode = inputs.detumble_only ? get_adcs_detumble_only_command() : get_adcs_do_point_command();
        if (enqueue_command(&mode) == SUCCESS) {
            last_detumble_only = inputs.detumble_only;
        }
    }
    // Ground events the board run doesn't model (adcs-c board_run.py doesn't send runs that have them)
    if (inputs.reboot || inputs.map_event != 0 || inputs.coil_event != 0 || inputs.override_kind != 0 || inputs.skip_fsw) {
        warning("adcs mock: plant event not supported on the board, ignored\n");
    }

    // A ground uplink reaches the ADCS task the same way a real one will: as a set TLE command
    if (inputs.has_posn_update) {
        memcpy(uplinked_tle.mean, inputs.posn_update, sizeof(uplinked_tle.mean));
        uplinked_tle.bstar = inputs.bstar;
        // A "no metadata" fault: the elements come without a usable epoch, which offer_tle() must reject
        uplinked_tle.epoch_jd = inputs.no_metadata ? NAN : inputs.tle_epoch_jd;
        uplinks++;

        command_t cmd = get_adcs_set_tle_command(&uplinked_tle);
        const status_t result = enqueue_command(&cmd);
        if (result == SUCCESS) {
            info("adcs mock: uplink %lu enqueued (n = %s rev/day, fit residual %s m)\n", (unsigned long)uplinks, fix3(uplinked_tle.mean[0]),
                 fix3(plant.tle_fit_resid_m));
        } else {
            warning("adcs mock: failed to enqueue uplink %lu: %d\n", (unsigned long)uplinks, result);
        }
    }
}

status_t adcs_mock_get_time(int *const unix_time, int *const jd_scalar, float *const jd_frac) {
    // The plant's "time invalid" fault: the clock can't be read
    if (!plant_ready || !inputs.time_valid) {
        return ERROR_NOT_READY;
    }
    *unix_time = inputs.unix_time;
    *jd_scalar = inputs.jd_scalar;
    *jd_frac = inputs.jd_frac;
    return SUCCESS;
}

static double nadir_p95_deg(void) {
    if (n_pointing == 0u) {
        return NAN;
    }
    const uint32_t target = (uint32_t)ceil(0.95 * (double)n_pointing);
    uint32_t seen = 0;
    for (size_t i = 0; i < MOCK_HIST_BINS; i++) {
        seen += nadir_hist[i];
        if (seen >= target) {
            return (double)(i + 1u) * MOCK_HIST_BIN_DEG; // upper edge of the bin: never optimistic
        }
    }
    return 180.0;
}

static void log_done(void) {
    info("MOCK_DONE seed=%lu orbits=%s armed=%d handoff_s=%s avail15=%s nadir_rms_pt=%s nadir_p95_pt=%s "
         "nadir_max_pt=%s pos_err_max_km=%s resets=%d n_settled=%lu uplinks=%lu step_ms_max=%lu\n",
         run_seed, fix3(run_orbits), armed, fix3(t_handoff_s), fix3(n_settled ? (double)n_good / (double)n_settled : NAN),
         fix3(n_pointing ? sqrt(nadir_sum_sq / (double)n_pointing) : NAN), fix3(nadir_p95_deg()),
         fix3(n_pointing ? nadir_max_deg : NAN), fix3(pos_err_max_km), body_get_filter_resets(), (unsigned long)n_settled,
         (unsigned long)uplinks, (unsigned long)step_ms_max);
}

// One 1 Hz score sample (called every 10 plant ticks)
static void score(const plant_truth_t *const truth) {
    const bool pointing = body_is_pointing();
    if (pointing && isnan(t_handoff_s)) {
        t_handoff_s = truth->t_s;
    }
    const double pos = position_error_km(truth);
    if (isfinite(pos) && pos > pos_err_max_km) {
        pos_err_max_km = pos;
    }
    if (isnan(t_handoff_s) || truth->t_s < t_handoff_s + orbit_period_s) {
        return;
    }
    const double e = nadir_error_deg(truth);
    n_settled++;
    if (pointing && e < MOCK_POINT_LIMIT_DEG) {
        n_good++;
    }
    if (pointing) {
        n_pointing++;
        nadir_sum_sq += e * e;
        nadir_max_deg = e > nadir_max_deg ? e : nadir_max_deg;
        const size_t bin = (size_t)(e / MOCK_HIST_BIN_DEG);
        nadir_hist[bin < MOCK_HIST_BINS ? bin : MOCK_HIST_BINS - 1u]++;
    }
}

void adcs_mock_step(const float *const currents, const TickType_t step_ticks) {
    const uint32_t step_ms = (uint32_t)(step_ticks * 1000u / configTICK_RATE_HZ);
    step_ms_max = step_ms > step_ms_max ? step_ms : step_ms_max;

    if (run_done) {
        // The run is over: the plant is frozen, and the score is repeated in case RTT dropped it
        if (++tick % MOCK_DONE_LOG_PERIOD_TICKS == 0u) {
            log_done();
        }
        return;
    }

    plant_step(&plant, currents);
    tick++;

    const bool pointing = body_is_pointing();
    if (pointing) {
        pointing_ticks++;
    }
    // Arm the deferred faults once the satellite has pointed for arm_after_s in a row (as plant_sim's arm_faults())
    pointing_streak_s = pointing ? pointing_streak_s + inputs.dt : 0.0;
    if (arm_after_s > 0.0 && !armed && pointing_streak_s >= arm_after_s) {
        plant_config_t c = deferred;
        plant_shift_fault_times(&c, plant.t);
        plant.cfg.faults = c.faults;
        plant.cfg.kick_on = c.kick_on;
        plant.cfg.kick_t_s = c.kick_t_s;
        plant.cfg.kick_len_s = c.kick_len_s;
        memcpy(plant.cfg.kick_dw, c.kick_dw, sizeof(plant.cfg.kick_dw));
        armed = true;
        info("adcs mock: faults armed at t %s s\n", fix3(plant.t));
    }

    if (tick % MOCK_LOG_PERIOD_TICKS != 0) {
        return;
    }

    plant_truth_t truth;
    plant_get_truth(&plant, &truth);
    score(&truth);
    if (run_orbits > 0.0 && truth.t_s >= run_orbits * orbit_period_s) {
        run_done = true;
        log_done();
        return;
    }
    const double *const w = truth.w_body_rad_s;
    const double rate_deg_s = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]) * MOCK_RAD_TO_DEG;

    info(
        "adcs mock: t %s s | pointing %d (%lu%% of run) | |w| %s deg/s | nadir err %s deg | est err %s deg | pos err %s km | "
        "sunlit %d | resets %d\n",
        fix3(truth.t_s), body_is_pointing(), (unsigned long)(100u * pointing_ticks / tick), fix3(rate_deg_s), fix3(nadir_error_deg(&truth)),
        fix3(estimate_error_deg(&truth)), fix3(position_error_km(&truth)), truth.sunlit, body_get_filter_resets());
    info("adcs mock: currents [%s, %s, %s] A | mag [%ld, %ld, %ld] nT | step %lu ms\n", fix3(currents[0]), fix3(currents[1]),
         fix3(currents[2]), isfinite(inputs.magnetometer[0]) ? (long)(inputs.magnetometer[0] * 1e9f) : 0,
         isfinite(inputs.magnetometer[1]) ? (long)(inputs.magnetometer[1] * 1e9f) : 0,
         isfinite(inputs.magnetometer[2]) ? (long)(inputs.magnetometer[2] * 1e9f) : 0,
         (unsigned long)(step_ticks * 1000u / configTICK_RATE_HZ));
}

#endif // PLANT_SIM
