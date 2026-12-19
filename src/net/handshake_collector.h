/**
 * @file handshake_collector.h
 * @brief Accumulate a WPA/WPA2 4-way handshake for one target BSSID (ADR-0009).
 *
 * The hardware-free "accumulate the set" half of the capture core. It is fed raw 802.11 frames
 * (as a promiscuous sniffer would later hand them over), keeps the ones that belong to its target
 * BSSID — the beacon and whichever of M1-M4 it sees — as **full frames**, and reports when it holds
 * enough to upload. It parses no nonces or MIC: `hcxpcapngtool` recovers those from the frames, so
 * extracting them on-device would be dead work (ADR-0009 decision #3). Host-unit-tested
 * (ADR-0004 lane 1); no radio, no filesystem, no `Serial`.
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "net/eapol.h"

namespace sapper {

/// One stored 802.11 frame (beacon or an EAPOL message), kept whole for pcap export. A frame
/// longer than kMaxFrameLen is never stored (the collector rejects it), so `len <= kMaxFrameLen`.
struct CapturedFrame {
    uint8_t data[kMaxFrameLen];
    uint16_t len = 0;

    bool present() const { return len > 0; }
};

/// The frames and identity of one target's handshake. Populated by HandshakeCollector; consumed by
/// serializeHandshake() (net/pcap.h). `msg[0..3]` are M1..M4.
struct CapturedHandshake {
    uint8_t bssid[6] = {0};
    char ssid[33] = {0};    ///< From the beacon; empty for a hidden network.
    uint8_t channel = 0;    ///< The channel the collector was told to watch; for later filenames.
    CapturedFrame beacon;
    CapturedFrame msg[4];

    bool hasBeacon() const { return beacon.present(); }
    bool has(HandshakeMessage message) const;

    /// The minimum a wpa-sec upload needs: beacon + an M1/M2 pair from one exchange (ADR-0009
    /// decision #3, pairing added by ADR-0115). M1 and M2 must share a station MAC and replay
    /// counter, read from the whole stored frames in the pure core; presence alone is not enough,
    /// or a solicited/crowded-RF mispair would be uploaded and rejected as "no valid handshakes."
    bool isWpaSecValid() const;
    /// A clientless-PMKID capture: beacon + an M1 whose Key Data carries a PMKID KDE (ADR-0110 #1).
    /// The second terminal condition beside isWpaSecValid() (a PMKID M1 has no M2), read at build
    /// time through the pure extractor (net/pmkid) off the whole M1 the collector already keeps, so
    /// ADR-0009 #3 / §4 #8 hold like the hc22000 WPA*02 4-way path. A 4-way capture is isWpaSecValid; a
    /// solicited or deauth-forced PMKID M1 is isPmkidValid; the engine (slice 2) treats either as a win.
    bool isPmkidValid() const;
    /// All four messages captured. Reported, but not required for upload.
    bool isComplete() const;
};

/**
 * @brief Collects one target BSSID's handshake from a stream of sniffed frames.
 *
 * `ingest()` keeps a frame only if it belongs to the target BSSID and is either the beacon or a
 * recognised EAPOL message; everything else — a foreign BSSID, a non-EAPOL data frame, an
 * unidentifiable EAPOL frame, or a frame past kMaxFrameLen — is dropped. An over-long frame is
 * dropped rather than truncated: a truncated frame in a pcap is a silently corrupt capture, which
 * fail-loud forbids (quality bar §3).
 */
class HandshakeCollector {
public:
    /// @param targetBssid the 6-byte BSSID to collect; @param channel the watched channel (stored
    /// on the handshake for later filename use, 0 if unknown).
    explicit HandshakeCollector(const uint8_t targetBssid[6], uint8_t channel = 0);

    /// Feed one raw 802.11 frame from the sniffer.
    void ingest(const uint8_t* frame, uint16_t len);

    bool hasBeacon() const { return handshake_.hasBeacon(); }
    bool has(HandshakeMessage message) const { return handshake_.has(message); }
    bool isWpaSecValid() const { return handshake_.isWpaSecValid(); }
    bool isPmkidValid() const { return handshake_.isPmkidValid(); }
    bool isComplete() const { return handshake_.isComplete(); }
    const CapturedHandshake& handshake() const { return handshake_; }

    /// Monotonic count of M1/M3 frames stored for the current target since the last retarget/reset
    /// (ADR-0141). Clockless by design: ingest() runs in the driver callback (§4 #10) with no clock, and
    /// the collector is host-tested without one, so the post-M1 deauth pause reads this counter app-task
    /// side (HuntEngine::maybeTransmitDeauth) and converts a change into the pause deadline with its own
    /// clock. Only M1 and M3 bump it (the messages that arm the pause, ADR-0141); M2/M4/beacon do not, and
    /// neither does an M1/M3 addressed to our own spoofed solicit STA (ADR-0110) — that is a message WE
    /// elicited, not a real client reassociating, so it must not pause deauth (else a co-armed solicit would
    /// starve it). The app-task read of this driver-task-written counter is the ADR-0033 / §4 #18 lock-free pattern: a torn
    /// read of an aligned uint32 is at worst one tick stale and the engine's != edge test tolerates it.
    uint32_t inFlightMsgSeq() const { return inFlightMsgSeq_; }

    /// Discard everything collected, keeping the target BSSID and channel.
    void reset();

    /// Discard everything collected and aim at a new target BSSID and channel. The endless hunt
    /// re-uses one collector across its round-robin of targets, so it re-targets rather than
    /// value-copying a multi-KB collector per target (ADR-0015). reset() keeps the current target.
    void retarget(const uint8_t targetBssid[6], uint8_t channel);

private:
    bool matchesTarget(const uint8_t* frame, uint16_t len) const;

    CapturedHandshake handshake_;
    uint32_t inFlightMsgSeq_ = 0;  // bumped on an M1/M3 store; the clockless post-M1 deauth-pause seam (ADR-0141).
};

}  // namespace sapper
