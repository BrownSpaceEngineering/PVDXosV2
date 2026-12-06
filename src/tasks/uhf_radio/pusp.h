#ifndef PUSP_H
#define PUSP_H
// PVDX UHF Synchronization Protocol (PUSP) Specification

#include <stdint.h>

// The ground opens a link with SYN -> SYN_ACK -> SRT, after which the ground has the turn. Whoever has the turn hands it
// over with YLD -> YLD_ACK -> SWC. The link is closed by the inactivity timeout on both sides
enum pusp_directive {
    SYN = 1,     // Ground -> sat: open a link
    SYN_ACK = 2, // Sat -> ground: SYN received
    SRT = 3,     // Ground -> sat: SYN_ACK received, link established, ground has the turn
    YLD = 4,     // Either side: I'm done sending, take the turn
    YLD_ACK = 5, // Either side: YLD received, ready to take the turn
    SWC = 6,     // Either side: YLD_ACK received, you have the turn now
    NTF = 7,     // Ground -> sat: carries only notification flags, no protocol meaning. Accepted in any state
};

typedef uint8_t pusp_directive_t;

typedef struct pusp_packet {
    pusp_directive_t dir : 8;
    uint8_t notifs : 8;
} pusp_packet_t;

// PUSP notification flags, in pusp_packet_t.notifs. Every directive from the ground carries them and the satellite acts
// on the transmit and power flags whatever the directive (see dispatch_pusp_immediate_cmd()). The satellite always sends 0
#define PUSP_NOTIF_DISABLE_TX (1u << 0) // Stop transmitting: the satellite only listens until PUSP_NOTIF_ENABLE_TX
#define PUSP_NOTIF_ENABLE_TX (1u << 1)  // Transmitting allowed again. Setting both bits at once is ignored
// Pass type, only read from a SYN: set for a UHF + S-band pass, clear for a UHF-only pass. On an S-band pass every CFDP
// PDU goes down on S-band (full duplex), uplink stays on UHF and the ground keeps the UHF turn for the whole pass. A SYN
// mid-pass with the same type restarts the link in the same pass; one with the other type ends the pass and starts a new
// one (see uhf_link_check()). Ignored on every other directive
#define PUSP_NOTIF_SBAND_PASS (1u << 2)
// Power override, a 2-bit field (bits 3-4) read from every directive: any value but NO_CHANGE sets the state machine's
// power override (power_override_t in states.h). FORCE_HIGH lasts POWER_FORCE_HIGH_DURATION_S from the last directive
// carrying it, then goes back to AUTO; FORCE_LOW and AUTO last until changed. None survives a reset (AUTO at boot).
// NO_CHANGE is 0 so that the directives that don't mean to change it, i.e. nearly all of them, leave it alone
#define PUSP_NOTIF_POWER_SHIFT 3
#define PUSP_NOTIF_POWER_MASK (3u << PUSP_NOTIF_POWER_SHIFT)
#define PUSP_NOTIF_POWER_NO_CHANGE (0u << PUSP_NOTIF_POWER_SHIFT)
#define PUSP_NOTIF_POWER_FORCE_LOW (1u << PUSP_NOTIF_POWER_SHIFT)
#define PUSP_NOTIF_POWER_AUTO (2u << PUSP_NOTIF_POWER_SHIFT)
#define PUSP_NOTIF_POWER_FORCE_HIGH (3u << PUSP_NOTIF_POWER_SHIFT)
// Receive-only pass, only read from a SYN, like PUSP_NOTIF_SBAND_PASS. The satellite skips the handshake: no SYN_ACK, it
// goes straight to ESTABLISH_RECV and never takes the turn, so the ground can push class 1 (unacknowledged) CFDP
// transactions, e.g. urgent commands. Always a UHF-only pass: PUSP_NOTIF_SBAND_PASS is ignored alongside it. Accepted even
// while transmit is disabled, since the satellite sends nothing; that pass is the one exception to LISTEN being the only
// state with transmit off. A SYN without the flag mid-pass upgrades to a normal link (SYN_ACK, SYN_RECV) if transmit is
// enabled, and is ignored if not. The pass ends on the link inactivity timeout. CFDP still sees a UHF pass, so anything it
// queues for downlink waits in the queue and is dropped when the next pass starts
#define PUSP_NOTIF_RX_ONLY_PASS (1u << 5)

#define PUSP_NOTIF_KNOWN                                                                                                                   \
    (PUSP_NOTIF_DISABLE_TX | PUSP_NOTIF_ENABLE_TX | PUSP_NOTIF_SBAND_PASS | PUSP_NOTIF_POWER_MASK |                                        \
     PUSP_NOTIF_RX_ONLY_PASS) // Bits 6-7 are unused

_Static_assert(sizeof(pusp_packet_t) == 2, "the PUSP payload is two bytes");
#endif // PUSP_H
