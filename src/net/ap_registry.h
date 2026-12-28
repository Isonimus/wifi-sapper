/**
 * @file ap_registry.h
 * @brief Pure beacon-based AP discovery: record the distinct APs a sweep hears (ADR-0013).
 *
 * The FrameConsumer for a discovery run (as HandshakeConsumer is for a capture run, slice-0012). Its
 * onFrame() parses each beacon the sniffer delivers and records each distinct BSSID once — with its
 * SSID and operating channel — into a bounded table. All 802.11 interpretation stays in this pure
 * core (reusing eapol.h); the radio never reaches it, so it is host-unit-tested (ADR-0004 lane 1).
 *
 * Concurrency: on device, onFrame() runs in the Wi-Fi-driver task while the enumeration is read from
 * the app task (ADR-0013). The table is append-only and first-sighting-wins, so an entry is fully
 * written before count() publishes it and is never mutated afterward — a single-producer/
 * single-consumer discipline that lets the reader see whole entries without a lock. reset() and the
 * concurrent read-out are still the owner's to sequence against onFrame (the engine, slice-4 — the
 * same constraint the collector carries, LEDGER).
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "net/radio_sniffer.h"

namespace sapper {

/// The most APs one sweep records before it reports overflow. Sized for a dense-but-realistic
/// environment; a fuller band sets overflowed() rather than silently dropping an AP (ADR-0013).
constexpr size_t kMaxDiscoveredAps = 64;

/// The most distinct stations one AP's observed-client count tracks before it saturates (ADR-0128). A
/// per-AP dedup table that size, so the RAM cost is bounded (kMaxDiscoveredAps * this * 6 bytes). Past
/// it the count floors here rather than growing — "at least this many clients" is signal enough for the
/// deauth-worth-it vs beacon-only distinction a later composite score draws. An architecture-derived
/// default like the dwell/backoff constants (tuning deferred, LEDGER).
constexpr size_t kMaxClientsPerAp = 4;

/// The RSSI an entry carries before a beacon has set it — the weakest possible value, so an entry that
/// was somehow never populated sorts into the deprioritised below-floor partition rather than being
/// treated as strong (ADR-0068 fail-toward-later-but-never-missed). Every recorded AP overwrites it with
/// the signal the seam forwarded. (Not the probe's `kRssiUnknown` 0-dBm sentinel in rssi_histogram.h: a
/// production entry always has a real reading, so there is no "unknown" to distinguish from 0 dBm here.)
constexpr int8_t kRssiUnset = INT8_MIN;

/// One discovered access point. `channel` is the beacon's DS-Parameter-Set channel, or the sweep
/// channel it was heard on when that element is absent (0 only if neither was known).
struct DiscoveredAp {
    uint8_t bssid[6] = {0};
    char ssid[33] = {0};  ///< Empty for a hidden network, or when the first-sighting beacon's SSID was unparseable.
    uint8_t channel = 0;
    bool isOpen = false;   ///< Open (unencrypted) BSS from the beacon Privacy bit — skipped in the hunt (ADR-0063).
    /// Confirmed hidden: the first-sighting beacon carried a *well-formed zero-length* SSID element (ADR-0146).
    /// False when the SSID is known non-empty AND when the beacon's SSID was unparseable (malformed/truncated):
    /// an undecidable read fails toward capturing (like isOpen/pmf), never toward a hard skip, so a named AP
    /// whose first beacon was corrupt is still targeted (the collector re-parses the SSID over the dwell).
    bool pmfRequired = false;  ///< RSN IE mandates Protected Management Frames (MFPR) — deauth is suppressed (ADR-0126).
    int8_t rssi = kRssiUnset;  ///< Discovery-time (first-sighting) RSSI from the seam — orders the hunt (ADR-0068).
    bool ssidHidden = false;   ///< Confirmed-hidden flag; see the doc above (ADR-0146).
};

/**
 * @brief The set of distinct stations seen exchanging data frames with one discovered AP (ADR-0128).
 *
 * Held in a parallel array indexed alongside the AP table, **not** inside DiscoveredAp: the AP's identity
 * is immutable once published (first-sighting-wins), whereas this tally keeps growing as data frames
 * arrive, so the two have different concurrency lifetimes and are kept apart. Still single-producer/
 * single-consumer: only onFrame (driver task) writes, appending a never-before-seen station MAC and then
 * release-storing `count`; a reader (app task) loads `count` with acquire and reads only macs[0..count),
 * each of which was fully written before the count that publishes it — the same discipline the AP table
 * itself uses, one level down. The count saturates at kMaxClientsPerAp (the dedup table is then full, so a
 * further distinct station cannot be deduplicated and is not counted — the figure stays a *distinct* count).
 */
struct ApClients {
    uint8_t macs[kMaxClientsPerAp][6] = {{0}};
    std::atomic<uint8_t> count{0};
};

/**
 * @brief Accumulates the distinct APs seen in a sweep, and each AP's distinct observed clients.
 *
 * onFrame() records a beacon carrying a BSSID: the first sighting of a BSSID is kept and later sightings
 * of it are dropped, so the table holds each AP once; a full table sets overflowed() rather than silently
 * dropping an AP (quality bar §3). A **data** frame instead feeds the observed-client count: its station
 * and BSSID are read by DS direction (stationMac/frameBssid), and if that BSSID is already discovered the
 * station is folded into the AP's distinct-client tally (ADR-0128). An individually-addressed station seen
 * exchanging data with an AP is evidence a deauth window could pay off, where a beacon-only AP is a
 * solicit-or-skip candidate; the count is a signal a later composite score reads, recorded here only.
 * Any other frame (control, non-beacon management, a data frame for an undiscovered BSSID) is ignored.
 */
class ApRegistry : public FrameConsumer {
public:
    /// Record a beacon's AP (see class contract) with @p rssi its discovery-time signal strength. Runs in
    /// the driver-task callback on device — a bounded, allocation-free parse, within §4 invariant #10
    /// (ADR-0011 decision #3). The RSSI is stored verbatim; the seam interprets no protocol (ADR-0068).
    void onFrame(const uint8_t* frame, uint16_t len, int8_t rssi) override;

    /// The channel the sweep is currently parked on, used as the fallback when a beacon carries no DS
    /// Parameter Set element. Set by the hop driver (app task) on each hop; read by onFrame.
    void setCurrentChannel(uint8_t channel) { currentChannel_.store(channel, std::memory_order_relaxed); }

    /// How many distinct APs have been recorded. Publishes the append-only table to a reader.
    size_t count() const { return count_.load(std::memory_order_acquire); }
    /// The @p i-th discovered AP; @p i must be < count().
    const DiscoveredAp& at(size_t i) const { return aps_[i]; }
    /// How many distinct stations have been seen exchanging data frames with the @p i-th AP (ADR-0128),
    /// saturating at kMaxClientsPerAp. @p i must be < count(); read app-task-side in target selection,
    /// never on the onFrame driver path (§4 #10). A best-effort signal: nonzero means clients were
    /// observed, but zero is weak evidence (a client whose data frame was not sniffed during the dwell
    /// still counts zero), so a consumer must not starve the clientless-solicit path on a zero count.
    size_t clientCount(size_t i) const { return clients_[i].count.load(std::memory_order_acquire); }
    /// The first distinct station observed exchanging data with the @p i-th AP (ADR-0128), as a 6-byte
    /// MAC, or nullptr if none was seen. The QoS-Null stimulator (ADR-0132) spoofs it: mechanism (3) needs
    /// a real associated client, so a clientless AP returns nullptr and the stimulator no-ops. Same
    /// single-producer/single-consumer discipline as clientCount — the acquire-load of `count` publishes a
    /// fully-written macs[0] — so it is read app-task-side at retarget, never on the onFrame driver path
    /// (§4 #10). @p i must be < count().
    const uint8_t* observedClient(size_t i) const {
        return clients_[i].count.load(std::memory_order_acquire) > 0 ? clients_[i].macs[0] : nullptr;
    }
    /// True once a new BSSID was dropped because the table was full — the enumeration is incomplete.
    bool overflowed() const { return overflowed_.load(std::memory_order_relaxed); }

    /// Discard every discovered AP. The owner sequences this against onFrame (LEDGER); not for use
    /// while a sweep is delivering frames.
    void reset();

private:
    /// Index of @p bssid in the recorded table, or -1 if not yet seen. Scans only published entries.
    int indexOf(const uint8_t* bssid) const;

    /// Record a beacon's AP (the discovery path extracted from onFrame). Driver task.
    void recordBeacon(const uint8_t* frame, uint16_t len, int8_t rssi);
    /// Fold a data frame's station into its BSSID's client tally, if that BSSID is discovered. Driver task.
    void recordClientFrame(const uint8_t* frame, uint16_t len);
    /// Append @p sta to the @p ap-th AP's distinct-client set if new and not yet saturated. Driver task.
    void noteClient(size_t ap, const uint8_t* sta);

    DiscoveredAp aps_[kMaxDiscoveredAps];
    ApClients clients_[kMaxDiscoveredAps];  ///< Parallel to aps_: the observed-client tally for each AP (ADR-0128).
    std::atomic<size_t> count_{0};
    std::atomic<uint8_t> currentChannel_{0};
    std::atomic<bool> overflowed_{false};
};

}  // namespace sapper
