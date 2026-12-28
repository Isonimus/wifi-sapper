/**
 * @file ap_registry.cpp
 * @brief Implementation of the pure beacon-based AP registry (ADR-0013).
 */
#include "net/ap_registry.h"

#include <cstring>

#include "net/eapol.h"

namespace sapper {
namespace {

/// Whether @p mac is group-addressed (the I/G bit, bit 0 of the first octet) — a multicast or broadcast
/// destination, not an individual station. A From-DS data frame's "station" address is its destination,
/// which can be a group address; counting one would inflate the client tally with traffic not bound to a
/// real client, so it is skipped (ADR-0128).
bool isGroupAddressed(const uint8_t* mac) { return (mac[0] & 0x01) != 0; }

}  // namespace

int ApRegistry::indexOf(const uint8_t* bssid) const {
    // Only the producer (onFrame) calls this, so a relaxed load of its own count is enough; the
    // release-store below is what publishes new entries to the app-task reader.
    const size_t n = count_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; ++i) {
        if (std::memcmp(aps_[i].bssid, bssid, sizeof(aps_[i].bssid)) == 0) return static_cast<int>(i);
    }
    return -1;
}

void ApRegistry::onFrame(const uint8_t* frame, uint16_t len, int8_t rssi) {
    // A beacon discovers an AP; a data frame feeds an already-discovered AP's observed-client count
    // (ADR-0128). Everything else (control, other management) is ignored.
    if (isBeacon(frame, len)) {
        recordBeacon(frame, len, rssi);
        return;
    }
    if (isDataFrame(frame, len)) recordClientFrame(frame, len);
}

void ApRegistry::recordBeacon(const uint8_t* frame, uint16_t len, int8_t rssi) {
    const uint8_t* bssid = frameBssid(frame, len);
    if (bssid == nullptr) return;  // too short to carry a BSSID.

    if (indexOf(bssid) >= 0) return;  // first sighting wins; the AP is already recorded.

    const size_t n = count_.load(std::memory_order_relaxed);
    if (n >= kMaxDiscoveredAps) {
        overflowed_.store(true, std::memory_order_relaxed);  // full: report, never silently drop.
        return;
    }

    // Fill the entry completely before publishing it: the release-store on count_ is what makes these
    // writes visible to the app-task reader, which reads count_ with acquire and only then the entry.
    DiscoveredAp& slot = aps_[n];
    std::memcpy(slot.bssid, bssid, sizeof(slot.bssid));
    // beaconSsid returns true with an empty string for a well-formed zero-length SSID (confirmed hidden),
    // and false for a malformed/truncated SSID IE. Record the distinction so target selection can skip a
    // *confirmed-hidden* AP (uncrackable, ADR-0146) while still targeting a named AP whose first-sighting
    // beacon was merely unparseable (fail toward capturing, like isOpen/pmf). Either way slot.ssid is set
    // (empty on both) for the HUD and the collector's own re-parse during the capture dwell.
    const bool ssidParsed = beaconSsid(frame, len, slot.ssid);
    slot.ssidHidden = ssidParsed && slot.ssid[0] == '\0';  // parsed a zero-length SSID element -> hidden.
    const uint8_t advertised = beaconChannel(frame, len);
    // The beacon's own DS-Parameter-Set channel is authoritative; fall back to the channel we are
    // sweeping only when the beacon does not state one (ADR-0013 decision #3).
    slot.channel = (advertised != 0) ? advertised : currentChannel_.load(std::memory_order_relaxed);
    slot.isOpen = beaconIsOpen(frame, len);  // recorded here so the hunt can skip an open AP (ADR-0063 #29).
    // PMF-Required is read off the beacon's RSN IE here, in the pure core (§4 #8), so the hunt can suppress a
    // wasted deauth against it (ADR-0126); only the Required tier gates behaviour, so the bool is enough.
    slot.pmfRequired = (beaconPmf(frame, len) == PmfStatus::Required);
    slot.rssi = rssi;  // discovery-time (first-sighting) signal — orders the hunt by a floor (ADR-0068 #31).

    count_.store(n + 1, std::memory_order_release);
}

void ApRegistry::recordClientFrame(const uint8_t* frame, uint16_t len) {
    const uint8_t* sta = stationMac(frame, len);
    if (sta == nullptr) return;              // not an infrastructure (To-DS xor From-DS) data frame.
    if (isGroupAddressed(sta)) return;        // a multicast/broadcast address is not an individual client.
    const uint8_t* bssid = frameBssid(frame, len);
    if (bssid == nullptr) return;             // too short to carry a BSSID.
    const int i = indexOf(bssid);
    if (i < 0) return;                        // the AP is not discovered yet; its beacon lands first.
    noteClient(static_cast<size_t>(i), sta);
}

void ApRegistry::noteClient(size_t ap, const uint8_t* sta) {
    ApClients& c = clients_[ap];
    const uint8_t n = c.count.load(std::memory_order_relaxed);  // producer-only write path; relaxed read of own count.
    for (uint8_t k = 0; k < n; ++k) {
        if (std::memcmp(c.macs[k], sta, sizeof(c.macs[k])) == 0) return;  // already counted this station.
    }
    if (n >= kMaxClientsPerAp) return;  // dedup table full: cannot keep the count distinct, so stop (saturate).
    // Write the MAC fully before the release-store on count publishes it to the app-task reader.
    std::memcpy(c.macs[n], sta, sizeof(c.macs[n]));
    c.count.store(static_cast<uint8_t>(n + 1), std::memory_order_release);
}

void ApRegistry::reset() {
    // Clear the client tallies before republishing an empty table, so a reused AP index starts at zero.
    for (size_t i = 0; i < kMaxDiscoveredAps; ++i) clients_[i].count.store(0, std::memory_order_relaxed);
    count_.store(0, std::memory_order_release);
    overflowed_.store(false, std::memory_order_relaxed);
}

}  // namespace sapper
