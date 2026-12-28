/**
 * @file test_ap_registry.cpp
 * @brief Native unit tests for the pure beacon-based AP registry (slice-0014 Scenario B, ADR-0013).
 *
 * Frames enter through onFrame() — the exact seam entry point the device's promiscuous callback calls
 * — so this proves discovery reaches the pure core through the real consumer, with no radio. It
 * covers distinct enumeration, first-sighting-wins deduplication, the DS-Parameter channel and its
 * sweep-channel fallback, non-beacon rejection, and bounded overflow.
 */
#include <unity.h>

#include <cstring>
#include <string>
#include <vector>

#include "net/ap_registry.h"

#include "../support/frame_builders.h"

using namespace sapper;
using sapper_test::buildBeacon;
using sapper_test::buildDataFrame;
using sapper_test::buildEapol;

/// A distinct locally-administered unicast station MAC keyed by @p id (ADR-0128 client-count tests).
static void makeClient(uint8_t out[6], uint8_t id) {
    const uint8_t mac[6] = {0x06, 0x00, 0x00, 0x00, 0x00, id};
    std::memcpy(out, mac, 6);
}

static const uint8_t kApA[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t kApB[6] = {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
static const uint8_t kClient[6] = {0x06, 0x01, 0x02, 0x03, 0x04, 0x05};

void setUp(void) {}
void tearDown(void) {}

// Signal levels straddling the ADR-0068 kRssiFloor (-80), for the RSSI-recording test; the default keeps
// every other test's beacons strong so nothing about them changes.
static constexpr int8_t kStrongRssi = -45;
static constexpr int8_t kWeakRssi = -85;

static void deliver(FrameConsumer& consumer, const std::vector<uint8_t>& frame, int8_t rssi = kStrongRssi) {
    consumer.onFrame(frame.data(), static_cast<uint16_t>(frame.size()), rssi);
}

/// Index of the entry whose BSSID matches @p bssid, or -1 (order of discovery is not asserted).
static int findAp(const ApRegistry& reg, const uint8_t bssid[6]) {
    for (size_t i = 0; i < reg.count(); ++i) {
        if (std::memcmp(reg.at(i).bssid, bssid, 6) == 0) return static_cast<int>(i);
    }
    return -1;
}

void test_records_distinct_aps_with_ssid_and_ds_channel(void) {
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Alpha", /*channel=*/1));
    deliver(reg, buildBeacon(kApB, "Bravo", /*channel=*/11));

    TEST_ASSERT_EQUAL_UINT32(2, reg.count());
    const int a = findAp(reg, kApA);
    const int b = findAp(reg, kApB);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0);
    TEST_ASSERT_EQUAL_STRING("Alpha", reg.at(a).ssid);
    TEST_ASSERT_EQUAL_UINT8(1, reg.at(a).channel);
    TEST_ASSERT_EQUAL_STRING("Bravo", reg.at(b).ssid);
    TEST_ASSERT_EQUAL_UINT8(11, reg.at(b).channel);
}

void test_duplicate_bssid_recorded_once_first_sighting_wins(void) {
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "First", /*channel=*/6));
    // A second beacon for the same BSSID with different details must not add a row or overwrite.
    deliver(reg, buildBeacon(kApA, "Second", /*channel=*/9));

    TEST_ASSERT_EQUAL_UINT32(1, reg.count());
    TEST_ASSERT_EQUAL_STRING("First", reg.at(0).ssid);
    TEST_ASSERT_EQUAL_UINT8(6, reg.at(0).channel);
}

void test_channel_falls_back_to_sweep_channel_when_ds_param_absent(void) {
    ApRegistry reg;
    reg.setCurrentChannel(3);  // the sweep is parked on channel 3.
    deliver(reg, buildBeacon(kApA, "NoChan"));  // beacon with no DS Parameter Set IE.

    TEST_ASSERT_EQUAL_UINT32(1, reg.count());
    TEST_ASSERT_EQUAL_UINT8(3, reg.at(0).channel);  // fell back to the sweep channel.
}

void test_ds_param_channel_overrides_sweep_channel(void) {
    // The beacon's own channel is authoritative even when it differs from where we heard it (an
    // adjacent-channel bleed during a sweep).
    ApRegistry reg;
    reg.setCurrentChannel(1);
    deliver(reg, buildBeacon(kApA, "Real", /*channel=*/6));
    TEST_ASSERT_EQUAL_UINT8(6, reg.at(0).channel);
}

void test_out_of_band_ds_channel_falls_back_to_sweep_channel(void) {
    // A corrupt DS Parameter Set (out-of-band value) is treated as no channel, so the registry uses
    // the sweep-channel fallback rather than recording an impossible channel (ADR-0013).
    ApRegistry reg;
    reg.setCurrentChannel(6);
    deliver(reg, buildBeacon(kApA, "Corrupt", /*channel=*/200));
    TEST_ASSERT_EQUAL_UINT32(1, reg.count());
    TEST_ASSERT_EQUAL_UINT8(6, reg.at(0).channel);
}

void test_non_beacon_frame_does_not_discover_an_ap(void) {
    // A data frame never creates an AP row — only a beacon discovers an AP (ADR-0128 keeps discovery
    // beacon-only; a data frame feeds the client count of an *already*-discovered AP, tested below).
    ApRegistry reg;
    deliver(reg, buildEapol(kApA, kClient, sapper_test::kKeyInfoM1, true));  // a data frame for an unknown AP.
    TEST_ASSERT_EQUAL_UINT32(0, reg.count());
}

void test_hidden_ssid_ap_is_recorded_with_empty_name(void) {
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "", /*channel=*/6));
    TEST_ASSERT_EQUAL_UINT32(1, reg.count());
    TEST_ASSERT_EQUAL_STRING("", reg.at(0).ssid);
    TEST_ASSERT_EQUAL_UINT8(6, reg.at(0).channel);
}

void test_confirmed_hidden_ssid_sets_the_hidden_flag(void) {
    // ADR-0146: a well-formed zero-length SSID element is a confirmed-hidden AP, so ssidHidden is set
    // (target selection skips it). A named AP leaves it false. Fail-before: the flag did not exist.
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "", /*channel=*/6));      // confirmed hidden (zero-length SSID IE).
    deliver(reg, buildBeacon(kApB, "Named", /*channel=*/1)); // named.
    const int a = findAp(reg, kApA);
    const int b = findAp(reg, kApB);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0);
    TEST_ASSERT_EQUAL_STRING("", reg.at(a).ssid);
    TEST_ASSERT_TRUE(reg.at(a).ssidHidden);   // parsed zero-length -> confirmed hidden.
    TEST_ASSERT_FALSE(reg.at(b).ssidHidden);  // a named AP is not hidden.
}

void test_malformed_first_beacon_leaves_hidden_flag_false(void) {
    // ADR-0146 fail-toward-capturing: a beacon whose SSID is unparseable (truncated before the SSID IE)
    // records an empty ssid BUT ssidHidden=false — so a real named AP whose first-sighting beacon was
    // corrupt is NOT hard-skipped as hidden (the registry is first-sighting-immutable, ADR-0068).
    ApRegistry reg;
    std::vector<uint8_t> truncated = buildBeacon(kApA, "RealName", /*channel=*/6);
    truncated.resize(36);  // 24-byte mgmt header + 12-byte fixed body only: no SSID IE -> beaconSsid=false.
    deliver(reg, truncated);
    const int a = findAp(reg, kApA);
    TEST_ASSERT_TRUE(a >= 0);                 // the AP is still discovered (BSSID present).
    TEST_ASSERT_EQUAL_STRING("", reg.at(a).ssid);
    TEST_ASSERT_FALSE(reg.at(a).ssidHidden);  // unparseable != confirmed-hidden: still a capture target.
}

void test_overflow_is_reported_not_silently_dropped(void) {
    ApRegistry reg;
    // Fill the table exactly, then push one more distinct BSSID past it.
    for (size_t i = 0; i <= kMaxDiscoveredAps; ++i) {
        uint8_t bssid[6] = {0x02, 0x00, 0x00, 0x00,
                            static_cast<uint8_t>(i >> 8), static_cast<uint8_t>(i & 0xFF)};
        deliver(reg, buildBeacon(bssid, "Net", /*channel=*/1));
    }
    TEST_ASSERT_EQUAL_UINT32(kMaxDiscoveredAps, reg.count());  // bounded, never grows past the cap.
    TEST_ASSERT_TRUE(reg.overflowed());                        // and the drop is surfaced, not hidden.
}

void test_records_open_flag_from_privacy_bit(void) {
    // The registry records each AP's open/encrypted state from the beacon Privacy bit, so the hunt can
    // skip an open network (ADR-0063 #29). Default buildBeacon is encrypted; open is the opt-in.
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Guest", /*channel=*/1, /*encrypted=*/false));
    deliver(reg, buildBeacon(kApB, "Secure", /*channel=*/6, /*encrypted=*/true));

    const int a = findAp(reg, kApA);
    const int b = findAp(reg, kApB);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0);
    TEST_ASSERT_TRUE(reg.at(a).isOpen);    // open network flagged,
    TEST_ASSERT_FALSE(reg.at(b).isOpen);   // encrypted one not.
}

void test_records_pmf_required_flag_from_rsn_ie(void) {
    // The registry records each AP's PMF-Required state from its RSN IE, so the hunt can suppress a wasted
    // deauth against it (ADR-0126). Only the Required tier gates behaviour: a PMF-Capable or a plain
    // encrypted AP records pmfRequired = false (deauth still attempted there).
    ApRegistry reg;
    deliver(reg, sapper_test::withRsnPmf(buildBeacon(kApA, "Modern", 1), sapper_test::RsnPmf::Required));
    deliver(reg, sapper_test::withRsnPmf(buildBeacon(kApB, "Optional", 6), sapper_test::RsnPmf::Capable));

    const int a = findAp(reg, kApA);
    const int b = findAp(reg, kApB);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0);
    TEST_ASSERT_TRUE(reg.at(a).pmfRequired);   // MFPR set -> deauth suppressed,
    TEST_ASSERT_FALSE(reg.at(b).pmfRequired);  // MFPC-only (or none) -> deauth attempted.
}

void test_plain_encrypted_ap_is_not_pmf_required(void) {
    // An ordinary WPA2 beacon with no RSN IE in this suite's builder advertises no PMF: pmfRequired = false,
    // so the pre-ADR-0126 deauth behaviour is unchanged for every existing test's beacons.
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Plain", 1));  // encrypted, but no RSN IE.
    TEST_ASSERT_EQUAL_UINT32(1, reg.count());
    TEST_ASSERT_FALSE(reg.at(0).pmfRequired);
}

void test_records_rssi_from_the_seam_first_sighting_wins(void) {
    // The registry records each AP's discovery-time RSSI from the value the seam forwards, so the hunt can
    // order targets by a floor (ADR-0068 #31). First-sighting-wins like the SSID/channel: a later, stronger
    // or weaker beacon for the same BSSID never overwrites the first reading (the registry's immutable,
    // lock-free append-only discipline).
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Alpha", /*channel=*/1), kStrongRssi);
    deliver(reg, buildBeacon(kApA, "Alpha", /*channel=*/1), kWeakRssi);  // same BSSID, weaker — must not win.
    deliver(reg, buildBeacon(kApB, "Bravo", /*channel=*/6), kWeakRssi);

    const int a = findAp(reg, kApA);
    const int b = findAp(reg, kApB);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0);
    TEST_ASSERT_EQUAL_INT8(kStrongRssi, reg.at(a).rssi);  // the first sighting's reading, kept.
    TEST_ASSERT_EQUAL_INT8(kWeakRssi, reg.at(b).rssi);
}

void test_reset_clears_the_enumeration(void) {
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Alpha", /*channel=*/1));
    TEST_ASSERT_EQUAL_UINT32(1, reg.count());
    reg.reset();
    TEST_ASSERT_EQUAL_UINT32(0, reg.count());
    TEST_ASSERT_FALSE(reg.overflowed());
}

void test_counts_distinct_clients_per_ap(void) {
    // A data frame exchanged with a discovered AP folds its station into that AP's distinct-client count
    // (ADR-0128), in either DS direction; a repeat of a counted station does not double-count, and a
    // beacon-only AP that saw no client traffic stays at zero.
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Busy", /*channel=*/1));
    deliver(reg, buildBeacon(kApB, "Quiet", /*channel=*/6));

    uint8_t c1[6], c2[6];
    makeClient(c1, 1);
    makeClient(c2, 2);
    deliver(reg, buildDataFrame(kApA, c1, /*fromAp=*/false));  // station -> AP (To-DS).
    deliver(reg, buildDataFrame(kApA, c2, /*fromAp=*/true));   // AP -> station (From-DS).
    deliver(reg, buildDataFrame(kApA, c1, /*fromAp=*/true));   // c1 again (other direction) — already counted.

    const int a = findAp(reg, kApA);
    const int b = findAp(reg, kApB);
    TEST_ASSERT_TRUE(a >= 0 && b >= 0);
    TEST_ASSERT_EQUAL_UINT32(2, reg.clientCount(a));  // two distinct stations, the repeat not re-counted.
    TEST_ASSERT_EQUAL_UINT32(0, reg.clientCount(b));  // beacon-only AP: no clients observed.
}

void test_client_frame_for_undiscovered_ap_is_dropped(void) {
    // A data frame whose BSSID has no beacon yet is dropped, not attributed to another AP (ADR-0128):
    // the station belongs to an AP we have not discovered, so it neither creates a row nor bleeds in.
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Known", /*channel=*/1));
    uint8_t c1[6];
    makeClient(c1, 1);
    deliver(reg, buildDataFrame(kApB, c1, /*fromAp=*/false));  // kApB never beaconed.

    TEST_ASSERT_EQUAL_UINT32(1, reg.count());          // no AP row created for kApB,
    const int a = findAp(reg, kApA);
    TEST_ASSERT_TRUE(a >= 0);
    TEST_ASSERT_EQUAL_UINT32(0, reg.clientCount(a));   // and kApA's count is untouched.
}

void test_group_addressed_station_is_not_counted(void) {
    // A From-DS frame's "station" is its destination, which can be a multicast/broadcast address; that is
    // not an individual client and must not inflate the count (ADR-0128).
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Net", /*channel=*/1));
    const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t multicast[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0x01};
    deliver(reg, buildDataFrame(kApA, broadcast, /*fromAp=*/true));
    deliver(reg, buildDataFrame(kApA, multicast, /*fromAp=*/true));

    const int a = findAp(reg, kApA);
    TEST_ASSERT_TRUE(a >= 0);
    TEST_ASSERT_EQUAL_UINT32(0, reg.clientCount(a));
}

void test_client_count_saturates_at_the_cap(void) {
    // More distinct stations than the dedup table tracks saturate the count at kMaxClientsPerAp rather
    // than growing unbounded — "at least this many" is signal enough, and the figure stays distinct (ADR-0128).
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Crowd", /*channel=*/1));
    for (uint8_t i = 0; i < kMaxClientsPerAp + 2; ++i) {
        uint8_t c[6];
        makeClient(c, static_cast<uint8_t>(i + 1));
        deliver(reg, buildDataFrame(kApA, c, /*fromAp=*/false));
    }
    const int a = findAp(reg, kApA);
    TEST_ASSERT_TRUE(a >= 0);
    TEST_ASSERT_EQUAL_UINT32(kMaxClientsPerAp, reg.clientCount(a));
}

void test_reset_clears_client_counts(void) {
    // reset() zeroes the observed-client tallies too, so a reused AP index starts fresh (ADR-0128).
    ApRegistry reg;
    deliver(reg, buildBeacon(kApA, "Net", /*channel=*/1));
    uint8_t c1[6];
    makeClient(c1, 1);
    deliver(reg, buildDataFrame(kApA, c1, /*fromAp=*/false));
    TEST_ASSERT_EQUAL_UINT32(1, reg.clientCount(findAp(reg, kApA)));

    reg.reset();
    deliver(reg, buildBeacon(kApA, "Net", /*channel=*/1));  // re-discovered at the same index 0.
    TEST_ASSERT_EQUAL_UINT32(0, reg.clientCount(findAp(reg, kApA)));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_records_distinct_aps_with_ssid_and_ds_channel);
    RUN_TEST(test_duplicate_bssid_recorded_once_first_sighting_wins);
    RUN_TEST(test_channel_falls_back_to_sweep_channel_when_ds_param_absent);
    RUN_TEST(test_ds_param_channel_overrides_sweep_channel);
    RUN_TEST(test_out_of_band_ds_channel_falls_back_to_sweep_channel);
    RUN_TEST(test_non_beacon_frame_does_not_discover_an_ap);
    RUN_TEST(test_hidden_ssid_ap_is_recorded_with_empty_name);
    RUN_TEST(test_confirmed_hidden_ssid_sets_the_hidden_flag);
    RUN_TEST(test_malformed_first_beacon_leaves_hidden_flag_false);
    RUN_TEST(test_records_open_flag_from_privacy_bit);
    RUN_TEST(test_records_pmf_required_flag_from_rsn_ie);
    RUN_TEST(test_plain_encrypted_ap_is_not_pmf_required);
    RUN_TEST(test_records_rssi_from_the_seam_first_sighting_wins);
    RUN_TEST(test_counts_distinct_clients_per_ap);
    RUN_TEST(test_client_frame_for_undiscovered_ap_is_dropped);
    RUN_TEST(test_group_addressed_station_is_not_counted);
    RUN_TEST(test_client_count_saturates_at_the_cap);
    RUN_TEST(test_reset_clears_client_counts);
    RUN_TEST(test_overflow_is_reported_not_silently_dropped);
    RUN_TEST(test_reset_clears_the_enumeration);
    return UNITY_END();
}
