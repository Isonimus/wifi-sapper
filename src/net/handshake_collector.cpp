/**
 * @file handshake_collector.cpp
 * @brief Implementation of the pure handshake accumulator (ADR-0009).
 */
#include "net/handshake_collector.h"

#include <cstring>

#include "net/pmkid.h"
#include "net/pmkid_solicit.h"  // defaultSolicitStaMac(): exclude our own solicited M1 from the deauth-pause trigger (ADR-0141).

namespace sapper {
namespace {

/// Map a handshake message to its slot in CapturedHandshake::msg (M1..M4 → 0..3), or -1 if the
/// message is not one of the four pairwise messages.
int messageSlot(HandshakeMessage message) {
    switch (message) {
        case HandshakeMessage::M1: return 0;
        case HandshakeMessage::M2: return 1;
        case HandshakeMessage::M3: return 2;
        case HandshakeMessage::M4: return 3;
        case HandshakeMessage::Unknown: return -1;
    }
    return -1;
}

void store(CapturedFrame& slot, const uint8_t* frame, uint16_t len) {
    std::memcpy(slot.data, frame, len);
    slot.len = len;
}

constexpr size_t kMacLen = 6;  ///< An 802.11 station address, for comparing M1's and M2's clients.

// Whether the stored M1 and M2 belong to one 4-way exchange: the same station and an equal replay
// counter (ADR-0115). The collector keeps only the latest M1 and latest M2 for the target BSSID
// (ADR-0009), so without this a solicited M1 addressed to our spoofed STA pairs with an ambient
// client's M2, and two concurrent exchanges on a busy AP cross their M1/M2 — either way an invalid
// handshake wpa-sec rejects. Read from the whole stored frames in the pure core (no field extracted
// in the collector, ADR-0009 #3 / §4 #8), like the hc22000 synthesis and the PMKID extraction.
bool m1m2FormPair(const CapturedHandshake& hs) {
    if (!hs.has(HandshakeMessage::M1) || !hs.has(HandshakeMessage::M2)) return false;

    // Same station. M1 is AP→client (the client is Addr1), M2 is client→AP (the client is Addr2);
    // stationMac picks the right one by the DS bits. A mismatch means the ANonce (M1) and the MIC
    // (M2) came from different stations (the solicited-M1-vs-ambient-M2 case).
    const uint8_t* m1Sta = stationMac(hs.msg[0].data, hs.msg[0].len);
    const uint8_t* m2Sta = stationMac(hs.msg[1].data, hs.msg[1].len);
    if (m1Sta == nullptr || m2Sta == nullptr) return false;
    if (std::memcmp(m1Sta, m2Sta, kMacLen) != 0) return false;

    // Equal replay counter. M2 echoes M1's counter within one exchange; a mismatch means the two
    // messages are from different handshakes even on the same station. Do NOT loosen this to
    // ANonce-equality to rescue an M1-retransmit-with-bumped-counter pair: that readmits the
    // nonce-corrected/rogue messagepairs and the cross-station mispair this guards against, and such
    // a pair self-corrects anyway when the client answers the retransmit (ADR-0115 Consequences).
    uint16_t m1EapolLen = 0;
    uint16_t m2EapolLen = 0;
    const uint8_t* m1Eapol = locateEapol(hs.msg[0].data, hs.msg[0].len, m1EapolLen);
    const uint8_t* m2Eapol = locateEapol(hs.msg[1].data, hs.msg[1].len, m2EapolLen);
    uint64_t m1Replay = 0;
    uint64_t m2Replay = 0;
    if (!eapolReplayCounter(m1Eapol, m1EapolLen, m1Replay)) return false;
    if (!eapolReplayCounter(m2Eapol, m2EapolLen, m2Replay)) return false;
    return m1Replay == m2Replay;
}

}  // namespace

bool CapturedHandshake::has(HandshakeMessage message) const {
    const int slot = messageSlot(message);
    return slot >= 0 && msg[slot].present();
}

bool CapturedHandshake::isWpaSecValid() const {
    // A non-empty ESSID is required (ADR-0146): both backends derive the crackable hash from the beacon
    // ESSID, so a hidden-SSID (empty beacon SSID) capture is uncrackable everywhere and wpa-sec rejects it
    // perpetually as "no valid handshakes/PMKIDs." Then a beacon plus an M1/M2 pair from one exchange, not
    // merely both present (ADR-0115): a mispaired M1/M2 yields a capture wpa-sec rejects as "no valid
    // handshakes."
    return ssid[0] != '\0' && hasBeacon() && m1m2FormPair(*this);
}

bool CapturedHandshake::isPmkidValid() const {
    // A non-empty ESSID is required (ADR-0146): a PMKID is crackable only paired with the beacon ESSID, so
    // a hidden-SSID PMKID M1 is uncrackable and wpa-sec rejects it forever (the observed stale-reject bug).
    if (ssid[0] == '\0' || !hasBeacon() || !has(HandshakeMessage::M1)) return false;
    const CapturedFrame& m1 = msg[0];
    uint16_t eapolLen = 0;
    const uint8_t* eapol = locateEapol(m1.data, m1.len, eapolLen);
    if (eapol == nullptr) return false;
    uint8_t pmkid[kPmkidLen];
    return extractPmkidFromEapol(eapol, eapolLen, pmkid);
}

bool CapturedHandshake::isComplete() const {
    return has(HandshakeMessage::M1) && has(HandshakeMessage::M2) && has(HandshakeMessage::M3) &&
           has(HandshakeMessage::M4);
}

HandshakeCollector::HandshakeCollector(const uint8_t targetBssid[6], uint8_t channel) {
    std::memcpy(handshake_.bssid, targetBssid, sizeof(handshake_.bssid));
    handshake_.channel = channel;
}

bool HandshakeCollector::matchesTarget(const uint8_t* frame, uint16_t len) const {
    const uint8_t* bssid = frameBssid(frame, len);
    return bssid != nullptr && std::memcmp(bssid, handshake_.bssid, sizeof(handshake_.bssid)) == 0;
}

void HandshakeCollector::ingest(const uint8_t* frame, uint16_t len) {
    if (frame == nullptr || len == 0 || len > kMaxFrameLen) return;  // reject, never truncate.
    if (!matchesTarget(frame, len)) return;                          // not our network.

    if (isBeacon(frame, len)) {
        store(handshake_.beacon, frame, len);
        // Build the display SSID in a stack scratch, then publish it to handshake_.ssid in ONE write —
        // never clear-then-fill in place. handshake_.ssid is read lock-free by the live-hunt snapshot on
        // the app task (ADR-0033, §4 #18) while beacons for the current target keep arriving on the
        // driver task; an in-place clear-then-fill would expose a transient empty name (a snapshot caught
        // mid-write would show no SSID). A scratch build writes the same complete value each time, so a
        // concurrent read always sees a consistent name. Empty on a hidden/malformed-SSID network; the
        // beacon bytes are stored either way, so the pcap is byte-exact regardless. Only overwrite on a
        // successful parse, so a later malformed beacon cannot wipe a good name (§4 #10: allocation-free).
        char ssidScratch[33];
        if (beaconSsid(frame, len, ssidScratch)) {
            std::memcpy(handshake_.ssid, ssidScratch, sizeof(handshake_.ssid));
        }
        return;
    }

    uint16_t eapolLen = 0;
    const uint8_t* eapol = locateEapol(frame, len, eapolLen);
    if (eapol == nullptr) return;  // a data frame, but not EAPOL.

    const int slot = messageSlot(identifyMessage(eapol, eapolLen));
    if (slot < 0) return;  // EAPOL, but not one of the four pairwise messages.

    // Pair write-once (ADR-0143): once the stored M1 and M2 form a wpa-sec-valid pair, freeze both
    // slots. The collector keeps only the latest M1/M2 (ADR-0009) and isWpaSecValid() is read on the
    // app task (ADR-0115) while frames keep overwriting slots on the driver task — so without this a
    // later mismatched M2 (a second client's, or a different replay) or a solicited M1 addressed to our
    // spoofed STA (ADR-0110) could clobber a good half and flip an already-valid capture back to invalid
    // inside one tick, losing the handshake before the app task drains it. M3/M4 are never frozen (not
    // the upload gate; a later one is harmless). The freeze engages only on a formed pair, so a mispair
    // (the ADR-0115 open window) still accumulates until the matching half lands. m1m2FormPair reads the
    // stored pair here (bounded, allocation-free), the same class of read ADR-0141 already does (§4 #8/#10).
    if ((slot == 0 || slot == 1) && m1m2FormPair(handshake_)) return;

    store(handshake_.msg[slot], frame, len);
    // Arm the post-M1 deauth pause (ADR-0141): M1 (slot 0) and M3 (slot 2) are the in-flight messages
    // whose arrival means the four-way is live, so a continued deauth burst now would sever it. Bump the
    // clockless counter the engine reads app-task side; M2 (slot 1) and M4 (slot 3) do not (by M2 the pair
    // is captured, by M4 the exchange is done). No clock here: ingest() runs in the driver callback (§4 #10).
    // Exclude an M1/M3 addressed to our own spoofed solicit STA (ADR-0110): that M1 is one WE elicited, not
    // a real client reassociating, so pausing deauth for it would let a co-armed solicit (whose cadence
    // equals postM1ListenMs by default) re-arm the pause every burst and starve deauth for the whole
    // window. Only a real client's M1/M3 should pause deauth. This is the spoofed-STA distinction
    // adversary:ADR-0245 names; M3 never reaches our STA (we never send M2) but is filtered uniformly.
    if (slot == 0 || slot == 2) {
        const uint8_t* sta = stationMac(frame, len);
        const bool toSolicitSta = sta != nullptr && std::memcmp(sta, defaultSolicitStaMac(), kMacLen) == 0;
        if (!toSolicitSta) ++inFlightMsgSeq_;
    }
}

void HandshakeCollector::reset() {
    // Value-init ({}) so the beacon/msg frame buffers are cleared, not just their len flags: a plain
    // `CapturedHandshake fresh;` leaves each CapturedFrame::data[] indeterminate (only len has an
    // NSDMI), and `handshake_ = fresh` would then copy that uninitialised memory (cppcheck uninitvar).
    CapturedHandshake fresh{};
    std::memcpy(fresh.bssid, handshake_.bssid, sizeof(fresh.bssid));
    fresh.channel = handshake_.channel;
    handshake_ = fresh;
    inFlightMsgSeq_ = 0;  // a fresh window: no in-flight message seen yet (ADR-0141).
}

void HandshakeCollector::retarget(const uint8_t targetBssid[6], uint8_t channel) {
    handshake_ = CapturedHandshake{};
    std::memcpy(handshake_.bssid, targetBssid, sizeof(handshake_.bssid));
    handshake_.channel = channel;
    inFlightMsgSeq_ = 0;  // a fresh target: no in-flight message seen yet (ADR-0141).
}

}  // namespace sapper
