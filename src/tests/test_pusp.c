/**
 * test_pusp.c
 *
 * Tests of the UHF task's PUSP state machine: the handlers in uhf_process.c and the helpers in uhf_state.c, driven
 * with made-up received frames. Directives are "sent" through uhf_transmit_pusp(), which only records them, since the
 * radio isn't set up yet when tests run.
 *
 * Tests run before the scheduler starts, so the tick count stays put: a deadline is expired by setting it to now.
 * BEACON and ESTABLISH_SEND's handlers, and LISTEN starting a beacon, use the radio and aren't tested here.
 */

#include "tests/test_pusp.h"

#include "ccsds/radio_routing.h"
#include "logging.h"
#include "tests/test.h"
#include "uhf_radio/uhf_radio_task.h"

#if defined(UNITTEST) && defined(TEST_PUSP)

static const uhf_rx_t RX_NONE = {.kind = UHF_RX_NONE};
static const uhf_rx_t RX_CFDP = {.kind = UHF_RX_CFDP, .item = NULL}; // NULL item: uhf_forward_cfdp() forwards nothing

static uhf_rx_t pusp_rx(pusp_directive_t dir) {
    return (uhf_rx_t){.kind = UHF_RX_PUSP, .dir = dir};
}

static uhf_rx_t pusp_rx_notifs(pusp_directive_t dir, uint8_t notifs) {
    return (uhf_rx_t){.kind = UHF_RX_PUSP, .dir = dir, .notifs = notifs};
}

// A ctx entered into state the normal way, just heard from the ground, with no beacon due. Clears the sent count
static uhf_ctx_t pusp_ctx(uhf_state_t state) {
    const TickType_t now = xTaskGetTickCount();
    uhf_ctx_t ctx = {.state = LISTEN, .last_rx = now, .next_beacon = now + pdMS_TO_TICKS(UHF_BEACON_PERIOD_MS)};
    uhf_enter_state(&ctx, state);
    uhf_pusp_tx_count = 0;
    return ctx;
}

// One main loop iteration after polling, as main_uhf_radio() does it
static uhf_state_t pusp_step(uhf_ctx_t *ctx, uhf_rx_t rx) {
    return uhf_step(ctx, &rx);
}

// True if exactly one directive, dir, was sent since the count was last cleared
static bool pusp_sent(pusp_directive_t dir) {
    return uhf_pusp_tx_count == 1 && uhf_pusp_tx_last == dir;
}

static void test_pusp_timing(void) {
    const TickType_t now = xTaskGetTickCount();
    PVDX_ASSERT_MSG(uhf_deadline_passed(now) && uhf_deadline_passed(now - 10), "deadline: now and past have passed\n");
    PVDX_ASSERT_MSG(!uhf_deadline_passed(now + 10), "deadline: future hasn't passed\n");

    uhf_ctx_t ctx = pusp_ctx(SYN_RECV);
    ctx.retries = 3;
    uhf_enter_state(&ctx, TRANS_TO_TX);
    PVDX_ASSERT_MSG(ctx.state == TRANS_TO_TX && ctx.retries == 0, "enter: resets the state's counters\n");
    PVDX_ASSERT_MSG(ctx.retry_deadline == now + pdMS_TO_TICKS(UHF_RETRY_MS), "enter: arms the retry timer\n");
    uhf_enter_state(&ctx, ESTABLISH_SEND);
    PVDX_ASSERT_MSG(ctx.yield_deadline == now + pdMS_TO_TICKS(UHF_TX_WINDOW_MS), "enter: sets the yield deadline\n");

    ctx = pusp_ctx(BEACON);
    PVDX_ASSERT_MSG(uhf_ticks_until_wake(&ctx) == 0, "wake: BEACON doesn't wait\n");
    ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(uhf_ticks_until_wake(&ctx) == pdMS_TO_TICKS(UHF_RADIO_WAIT_MS), "wake: capped by UHF_RADIO_WAIT_MS\n");
    ctx = pusp_ctx(SYN_RECV);
    ctx.retry_deadline = now + 10;
    PVDX_ASSERT_MSG(uhf_ticks_until_wake(&ctx) == 10, "wake: at the retry deadline\n");
    ctx.retry_deadline = now;
    PVDX_ASSERT_MSG(uhf_ticks_until_wake(&ctx) == 0, "wake: retry deadline passed\n");
}

// A whole link: the ground opens it, has the turn, hands it to us, and we hand it back
static void test_pusp_handshake(void) {
    uhf_ctx_t ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV && pusp_sent(SYN_ACK), "LISTEN: SYN -> SYN_ACK, SYN_RECV\n");

    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SRT)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0, "SYN_RECV: SRT -> ESTABLISH_RECV\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD)) == TRANS_TO_TX && pusp_sent(YLD_ACK), "ESTABLISH_RECV: YLD -> YLD_ACK, TRANS_TO_TX\n");

    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SWC)) == ESTABLISH_SEND && uhf_pusp_tx_count == 0, "TRANS_TO_TX: SWC -> ESTABLISH_SEND\n");

    // ESTABLISH_SEND's handler uses the radio, so pick up after it has sent YLD
    ctx = pusp_ctx(TRANS_TO_RX);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD_ACK)) == ESTABLISH_RECV && pusp_sent(SWC), "TRANS_TO_RX: YLD_ACK -> SWC, ESTABLISH_RECV\n");
}

// Lost or duplicated directives, and packets that come in a state that isn't expecting them
static void test_pusp_recovery(void) {
    uhf_ctx_t ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_CFDP) == LISTEN && uhf_pusp_tx_count == 0, "LISTEN: CFDP dropped without a link\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SRT)) == LISTEN && uhf_pusp_tx_count == 0, "LISTEN: stray directive ignored\n");

    ctx = pusp_ctx(SYN_RECV);
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_CFDP) == ESTABLISH_RECV, "SYN_RECV: CFDP stands in for a lost SRT\n");

    ctx = pusp_ctx(SYN_RECV);
    ctx.retry_deadline = xTaskGetTickCount();
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV && pusp_sent(SYN_ACK), "SYN_RECV: duplicate SYN -> SYN_ACK again\n");
    PVDX_ASSERT_MSG(!uhf_deadline_passed(ctx.retry_deadline), "SYN_RECV: duplicate SYN re-arms the retry timer\n");

    ctx = pusp_ctx(ESTABLISH_RECV);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD_ACK)) == ESTABLISH_RECV && pusp_sent(SWC),
                    "ESTABLISH_RECV: duplicate YLD_ACK -> SWC again\n");
    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SRT)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0, "ESTABLISH_RECV: duplicate SRT ignored\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV && pusp_sent(SYN_ACK), "ESTABLISH_RECV: SYN restarts the link\n");

    ctx = pusp_ctx(TRANS_TO_TX);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD)) == TRANS_TO_TX && pusp_sent(YLD_ACK), "TRANS_TO_TX: duplicate YLD -> YLD_ACK again\n");

    ctx = pusp_ctx(TRANS_TO_RX);
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_CFDP) == ESTABLISH_RECV, "TRANS_TO_RX: CFDP means the ground took the turn\n");
}

// Each state waiting for a reply re-sends on timeout and gives up to LISTEN after UHF_MAX_RETRIES re-sends
static void test_pusp_retries(void) {
    static const struct {
        uhf_state_t state;
        pusp_directive_t resend;
    } waiting[] = {{SYN_RECV, SYN_ACK}, {TRANS_TO_TX, YLD_ACK}, {TRANS_TO_RX, YLD}};

    for (size_t i = 0; i < sizeof(waiting) / sizeof(waiting[0]); i++) {
        uhf_ctx_t ctx = pusp_ctx(waiting[i].state);
        PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == waiting[i].state && uhf_pusp_tx_count == 0,
                        "retry: nothing sent before the deadline\n");

        ctx.retry_deadline = xTaskGetTickCount();
        PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == waiting[i].state && pusp_sent(waiting[i].resend) && ctx.retries == 1,
                        "retry: re-sent on timeout\n");

        ctx.retries = UHF_MAX_RETRIES;
        ctx.retry_deadline = xTaskGetTickCount();
        PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == LISTEN, "retry: gives up to LISTEN\n");
    }
}

// A link state drops back to LISTEN once nothing has come from the ground for UHF_LINK_TIMEOUT_MS
static void test_pusp_inactivity(void) {
    const TickType_t timeout = pdMS_TO_TICKS(UHF_LINK_TIMEOUT_MS);

    uhf_ctx_t ctx = pusp_ctx(ESTABLISH_RECV);
    ctx.last_rx = xTaskGetTickCount() - timeout;
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == ESTABLISH_RECV, "inactivity: link kept at the timeout\n");
    ctx.last_rx = xTaskGetTickCount() - timeout - 1;
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == LISTEN, "inactivity: link dropped after the timeout\n");
}

// The ground turns transmit off and on with notification flags, on any directive. While off, the task only listens
static void test_pusp_tx_toggle(void) {
    PVDX_ASSERT_MSG(uhf_tx_is_enabled(), "toggle: transmit enabled at boot\n");

    uhf_ctx_t ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(NTF)) == LISTEN && uhf_pusp_tx_count == 0, "toggle: NTF alone does nothing\n");

    // Flags on a normal directive mid-link drop the link without answering it
    ctx = pusp_ctx(ESTABLISH_RECV);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(YLD, PUSP_NOTIF_DISABLE_TX)) == LISTEN && uhf_pusp_tx_count == 0,
                    "toggle: disable mid-link -> LISTEN, nothing sent\n");
    PVDX_ASSERT_MSG(!uhf_tx_is_enabled(), "toggle: transmit disabled\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == LISTEN && uhf_pusp_tx_count == 0, "toggle: SYN ignored while disabled\n");

    ctx = pusp_ctx(SYN_RECV);
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == LISTEN && uhf_pusp_tx_count == 0, "toggle: any other state -> LISTEN while disabled\n");

    PVDX_ASSERT_MSG(!dispatch_pusp_immediate_cmd(PUSP_NOTIF_DISABLE_TX | PUSP_NOTIF_ENABLE_TX) && !uhf_tx_is_enabled(),
                    "toggle: both bits ignored\n");

    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(NTF, PUSP_NOTIF_ENABLE_TX)) == LISTEN && uhf_tx_is_enabled(),
                    "toggle: NTF re-enables transmit\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV && pusp_sent(SYN_ACK), "toggle: SYN answered once re-enabled\n");

    // A SYN carrying the enable flag is answered straight away
    dispatch_pusp_immediate_cmd(PUSP_NOTIF_DISABLE_TX);
    ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_ENABLE_TX)) == SYN_RECV && pusp_sent(SYN_ACK),
                    "toggle: SYN with enable flag answered\n");
}

// The power field (bits 3-4) on any directive: 0 changes nothing, so ordinary directives don't reset an override. The
// update it sends to the state machine is skipped before the scheduler starts, so only the decoding is checked here
static void test_pusp_power(void) {
    power_override_t mode = NUM_POWER_OVERRIDES;
    PVDX_ASSERT_MSG(!pusp_notif_power_override(0, &mode) && mode == NUM_POWER_OVERRIDES, "power: 00 is no change\n");
    PVDX_ASSERT_MSG(!pusp_notif_power_override(PUSP_NOTIF_SBAND_PASS | PUSP_NOTIF_ENABLE_TX, &mode), "power: other flags aren't power\n");
    PVDX_ASSERT_MSG(pusp_notif_power_override(PUSP_NOTIF_POWER_FORCE_LOW, &mode) && mode == FORCE_LOW, "power: 01 is FORCE_LOW\n");
    PVDX_ASSERT_MSG(pusp_notif_power_override(PUSP_NOTIF_POWER_AUTO, &mode) && mode == AUTO, "power: 10 is AUTO\n");
    PVDX_ASSERT_MSG(pusp_notif_power_override(PUSP_NOTIF_POWER_FORCE_HIGH, &mode) && mode == FORCE_HIGH, "power: 11 is FORCE_HIGH\n");
    PVDX_ASSERT_MSG(pusp_notif_power_override(PUSP_NOTIF_POWER_FORCE_HIGH | PUSP_NOTIF_SBAND_PASS, &mode) && mode == FORCE_HIGH,
                    "power: decoded alongside other flags\n");

    // Power bits leave transmit alone, and the transmit flags still work when power bits come with them
    PVDX_ASSERT_MSG(!dispatch_pusp_immediate_cmd(PUSP_NOTIF_POWER_FORCE_HIGH) && uhf_tx_is_enabled(), "power: transmit untouched\n");
    PVDX_ASSERT_MSG(dispatch_pusp_immediate_cmd(PUSP_NOTIF_POWER_FORCE_LOW | PUSP_NOTIF_DISABLE_TX) && !uhf_tx_is_enabled(),
                    "power: disable still applied with power bits\n");
    PVDX_ASSERT_MSG(dispatch_pusp_immediate_cmd(PUSP_NOTIF_POWER_AUTO | PUSP_NOTIF_ENABLE_TX) && uhf_tx_is_enabled(),
                    "power: enable still applied with power bits\n");

    // A SYN carrying FORCE_HIGH still opens the link: that's how the ground gets a pass with the battery low
    uhf_ctx_t ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_POWER_FORCE_HIGH)) == SYN_RECV && pusp_sent(SYN_ACK),
                    "power: SYN with FORCE_HIGH answered\n");
}

// Every CFDP stream on radio, and the UHF task's own streams on UHF
static bool routed_to(radio_id_t radio) {
    return radio_route_radio(RADIO_STREAM_PEROVSKITE) == radio && radio_route_radio(RADIO_STREAM_IMAGE) == radio &&
        radio_route_radio(RADIO_STREAM_CFDP_REPLY) == radio && radio_route_radio(RADIO_STREAM_UPLINK_CMD) == radio &&
        radio_route_radio(RADIO_STREAM_TELEMETRY) == RADIO_UHF && radio_route_radio(RADIO_STREAM_PUSP) == RADIO_UHF;
}

// The SYN that opens a pass says whether it's UHF + S-band. A SYN of the other type mid-pass starts a new pass
static void test_pusp_pass_type(void) {
    uhf_ctx_t ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(NTF, PUSP_NOTIF_SBAND_PASS)) == LISTEN && uhf_pusp_tx_count == 0,
                    "pass: S-band flag on NTF starts nothing\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_SBAND_PASS)) == SYN_RECV && pusp_sent(SYN_ACK),
                    "pass: SYN with S-band flag answered\n");
    radio_link_view_t view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && view.sband && ctx.sband_pass, "pass: S-band pass started\n");
    PVDX_ASSERT_MSG(routed_to(RADIO_SBAND), "routing: CFDP on S-band during an S-band pass\n");
    const uint32_t pass = view.pass;

    // The flag only counts on a SYN
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SRT)) == ESTABLISH_RECV, "pass: SRT without the flag\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(NTF)) == ESTABLISH_RECV, "pass: NTF without the flag\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.sband && view.pass == pass, "pass: type kept without the flag on other directives\n");

    // A SYN of the same type restarts the link in the same pass
    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_SBAND_PASS)) == SYN_RECV && pusp_sent(SYN_ACK),
                    "pass: same-type SYN restarts the link\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && view.sband && view.pass == pass, "pass: same-type SYN keeps the pass\n");

    // A SYN of the other type ends the pass and starts a new one
    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV && pusp_sent(SYN_ACK), "pass: other-type SYN answered\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && !view.sband && view.pass == pass + 1, "pass: other-type SYN starts a new UHF pass\n");
    PVDX_ASSERT_MSG(routed_to(RADIO_UHF), "routing: everything on UHF during a UHF pass\n");

    // Losing the link ends the pass
    ctx.last_rx = xTaskGetTickCount() - pdMS_TO_TICKS(UHF_LINK_TIMEOUT_MS) - 1;
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == LISTEN, "pass: link timeout -> LISTEN\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(!view.link_up && !view.sband && routed_to(RADIO_UHF), "pass: no pass, everything on UHF\n");

    // A SYN without the flag opens a UHF pass
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV, "pass: SYN without the flag answered\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && !view.sband && !ctx.sband_pass, "pass: UHF pass started\n");
    uhf_enter_state(&ctx, LISTEN);
}

// A SYN with the receive-only flag skips the handshake: straight to ESTABLISH_RECV, a UHF pass, nothing ever sent
static void test_pusp_rx_only(void) {
    uhf_ctx_t ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(NTF, PUSP_NOTIF_RX_ONLY_PASS)) == LISTEN && uhf_pusp_tx_count == 0,
                    "rx-only: flag on NTF starts nothing\n");

    // The S-band flag is ignored alongside it
    PVDX_ASSERT_MSG(
        pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_RX_ONLY_PASS | PUSP_NOTIF_SBAND_PASS)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
        "rx-only: SYN -> ESTABLISH_RECV, no SYN_ACK\n");
    radio_link_view_t view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && !view.sband && !ctx.sband_pass && ctx.rx_only_pass, "rx-only: UHF pass started\n");
    PVDX_ASSERT_MSG(routed_to(RADIO_UHF), "rx-only: everything on UHF\n");
    const uint32_t pass = view.pass;

    // The ground keeps the turn
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_CFDP) == ESTABLISH_RECV, "rx-only: CFDP forwarded\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0, "rx-only: YLD ignored\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD_ACK)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0, "rx-only: YLD_ACK ignored\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SRT, PUSP_NOTIF_RX_ONLY_PASS)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
                    "rx-only: SRT ignored\n");

    // A repeated receive-only SYN stays in the same pass, still silent
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_RX_ONLY_PASS)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
                    "rx-only: repeated SYN stays silent\n");
    PVDX_ASSERT_MSG(radio_link_view().pass == pass, "rx-only: repeated SYN keeps the pass\n");

    // A SYN without the flag upgrades to a normal link in the same UHF pass
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == SYN_RECV && pusp_sent(SYN_ACK) && !ctx.rx_only_pass,
                    "rx-only: plain SYN upgrades to a normal link\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && !view.sband && view.pass == pass, "rx-only: upgrade keeps the pass\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SRT)) == ESTABLISH_RECV, "rx-only: SRT after the upgrade\n");
    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(YLD)) == TRANS_TO_TX && pusp_sent(YLD_ACK), "rx-only: upgraded link yields normally\n");

    // A receive-only SYN mid-handshake drops back to receiving, silently
    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_RX_ONLY_PASS)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
                    "rx-only: SYN in TRANS_TO_TX -> ESTABLISH_RECV\n");

    // A receive-only SYN in an S-band pass starts a new, UHF, pass
    uhf_enter_state(&ctx, LISTEN);
    ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_SBAND_PASS)) == SYN_RECV, "rx-only: S-band pass opened\n");
    const uint32_t sband_pass = radio_link_view().pass;
    uhf_pusp_tx_count = 0;
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_RX_ONLY_PASS)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
                    "rx-only: SYN in an S-band pass, no SYN_ACK\n");
    view = radio_link_view();
    PVDX_ASSERT_MSG(view.link_up && !view.sband && view.pass == sband_pass + 1, "rx-only: new UHF pass\n");

    // With transmit disabled: opened, kept, and a plain SYN is ignored rather than answered
    uhf_enter_state(&ctx, LISTEN);
    dispatch_pusp_immediate_cmd(PUSP_NOTIF_DISABLE_TX);
    ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_RX_ONLY_PASS)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
                    "rx-only: opened with transmit disabled\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_CFDP) == ESTABLISH_RECV, "rx-only: kept with transmit disabled\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx(SYN)) == ESTABLISH_RECV && uhf_pusp_tx_count == 0,
                    "rx-only: plain SYN ignored with transmit disabled\n");
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(NTF, PUSP_NOTIF_DISABLE_TX)) == ESTABLISH_RECV,
                    "rx-only: disable mid-pass keeps the pass\n");

    // A normal link with transmit disabled still drops, even after a receive-only pass
    ctx.rx_only_pass = false;
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == LISTEN, "rx-only: normal link dropped with transmit disabled\n");
    dispatch_pusp_immediate_cmd(PUSP_NOTIF_ENABLE_TX);

    // The inactivity timeout ends it
    ctx = pusp_ctx(LISTEN);
    PVDX_ASSERT_MSG(pusp_step(&ctx, pusp_rx_notifs(SYN, PUSP_NOTIF_RX_ONLY_PASS)) == ESTABLISH_RECV, "rx-only: reopened\n");
    ctx.last_rx = xTaskGetTickCount() - pdMS_TO_TICKS(UHF_LINK_TIMEOUT_MS) - 1;
    PVDX_ASSERT_MSG(pusp_step(&ctx, RX_NONE) == LISTEN && uhf_pusp_tx_count == 0, "rx-only: link timeout -> LISTEN\n");
    PVDX_ASSERT_MSG(!radio_link_view().link_up, "rx-only: pass ended\n");
}

void test_pusp(void) {
    test_log("----- testing pusp -----\n");
    test_pusp_timing();
    test_pusp_handshake();
    test_pusp_recovery();
    test_pusp_retries();
    test_pusp_inactivity();
    test_pusp_tx_toggle();
    test_pusp_pass_type();
    test_pusp_rx_only();
    test_pusp_power();
}

#endif // UNITTEST && TEST_PUSP
