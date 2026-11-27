/**
 * @file test_hunt_engine.cpp
 * @brief Native unit tests for the endless-AutoHunt state machine (slice-0016 Scenarios A-D, ADR-0015).
 *
 * The whole loop is driven through an injected fake RadioSniffer and a fake clock — no radio. Frames
 * enter through the fake sniffer's deliver(), which calls the exact onFrame() the device callback
 * calls (§4 invariant #2), so this proves the orchestration reaches the pure sinks through the real
 * seam. It covers the discover→capture→advance loop, the full-enumeration round-robin, the
 * retune-failure skip, and the quiesce settle that gates every sink clear.
 */
#include <unity.h>

#include <array>
#include <cstring>
#include <vector>

#include "net/ap_registry.h"
#include "net/cracked_lookup.h"
#include "net/deauth.h"
#include "net/hunt_engine.h"
#include "net/pmkid_solicit.h"  // kSolicitAuthFrameLen, defaultSolicitStaMac: assert the solicit frames.
#include "net/submitted_lookup.h"

#include "../support/fake_radio_sniffer.h"
#include "../support/fake_raw_transmitter.h"
#include "../support/frame_builders.h"

using namespace sapper;
using sapper_test::buildBeacon;
using sapper_test::buildEapol;
using sapper_test::buildPmkidM1;
using sapper_test::FakeRadioSniffer;
using sapper_test::FakeRawTransmitter;

static const uint8_t kApA[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t kApB[6] = {0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
static const uint8_t kApC[6] = {0x02, 0x01, 0x02, 0x03, 0x04, 0x05};
static const uint8_t kClient[6] = {0x06, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E};
static uint8_t kHopChannels[3] = {1, 6, 11};
// A PMKID for the clientless-PMKID M1 fixture (ADR-0110); its bytes are opaque to the engine.
static const uint8_t kPmkid[16] = {
    0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70, 0x81,
    0x92, 0xa3, 0xb4, 0xc5, 0xd6, 0xe7, 0xf8, 0x09};
// 802.11 frame-control first byte of the solicit frames (pmkid_solicit.cpp), for asserting which frame
// the injector transmitted: 0xB0 management/authentication, 0x00 management/association-request.
static constexpr uint8_t kFcAuth = 0xB0;
static constexpr uint8_t kFcAssocReq = 0x00;

// Signal levels straddling the ADR-0068 kRssiFloor (-80) for the RSSI-floor ordering tests. kStrongRssi and
// kVeryStrongRssi are both above the floor (kVeryStrongRssi the stronger, to prove no strongest-first sort
// within a partition); kWeakRssi is below it. The default deliver() rssi is strong, so every other test's
// APs share the above-floor partition and keep their plain discovery-order sequence.
static constexpr int8_t kVeryStrongRssi = -30;
static constexpr int8_t kStrongRssi = -45;
static constexpr int8_t kWeakRssi = -85;

// Short windows keep the deterministic tick sequence readable; the logic is clock-driven, not
// wall-clock, so the absolute values only need to be internally consistent.
static HuntConfig testConfig() {
    HuntConfig c;
    c.dwellMs = 10;
    c.discoverWindowMs = 30;
    c.captureWindowMs = 30;
    c.settleMs = 5;
    c.deauthIntervalMs = 10;  // short cadence so a burst-then-gap is visible within a capture window.
    c.solicitIntervalMs = 20;    // short solicit cadence so a second burst is reachable within a window.
    c.solicitInterFrameMs = 5;   // short auth->assoc gap so the two-phase burst is visible across ticks.
    return c;
}

struct RecordingObserver : public CaptureReadyObserver {
    std::vector<std::array<uint8_t, 6>> captured;
    void onCaptureReady(const CapturedHandshake& handshake) override {
        // The engine reports only a valid capture, now either terminal condition (ADR-0110 #1): a
        // wpa-sec-valid 4-way or a clientless-PMKID M1.
        TEST_ASSERT_TRUE(handshake.isWpaSecValid() || handshake.isPmkidValid());
        std::array<uint8_t, 6> bssid{};
        std::memcpy(bssid.data(), handshake.bssid, 6);
        captured.push_back(bssid);
    }
};

// A fake CrackedLookup (gate B, ADR-0061 #28): reports a fixed set of BSSIDs as already recovered, the
// same membership contract CrackedManifest implements over its §4 #12 find() path.
struct FakeCrackedLookup : public CrackedLookup {
    std::vector<std::array<uint8_t, 6>> cracked;
    void markCracked(const uint8_t bssid[6]) {
        std::array<uint8_t, 6> b{};
        std::memcpy(b.data(), bssid, 6);
        cracked.push_back(b);
    }
    bool isCracked(const uint8_t bssid[6]) const override {
        for (const auto& b : cracked) {
            if (std::memcmp(b.data(), bssid, 6) == 0) return true;
        }
        return false;
    }
};

// A fake SubmittedLookup (gate C, ADR-0065 #30): reports a fixed set of BSSIDs as already submitted to
// wpa-sec — the read contract SubmittedManifest implements over its set membership.
struct FakeSubmittedLookup : public SubmittedLookup {
    std::vector<std::array<uint8_t, 6>> submitted;
    void markSubmitted(const uint8_t bssid[6]) {
        std::array<uint8_t, 6> b{};
        std::memcpy(b.data(), bssid, 6);
        submitted.push_back(b);
    }
    bool isSubmitted(const uint8_t bssid[6]) const override {
        for (const auto& b : submitted) {
            if (std::memcmp(b.data(), bssid, 6) == 0) return true;
        }
        return false;
    }
};

void setUp(void) {}
void tearDown(void) {}

static bool bssidIs(const uint8_t* got, const uint8_t* want) {
    return got != nullptr && std::memcmp(got, want, 6) == 0;
}

/// Deliver a full wpa-sec-valid handshake (beacon + M1 + M2) for @p bssid into the sniffer.
static void deliverHandshake(FakeRadioSniffer& sniffer, const uint8_t bssid[6], int channel) {
    sniffer.deliver(buildBeacon(bssid, "Net", channel));
    sniffer.deliver(buildEapol(bssid, kClient, sapper_test::kKeyInfoM1, true));
    sniffer.deliver(buildEapol(bssid, kClient, sapper_test::kKeyInfoM2, false));
}

void test_discovers_then_captures_then_advances(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));

    // Two distinct APs beacon during the discovery window (each on its own channel).
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(0);
    engine.tick(10);
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(20);
    TEST_ASSERT_EQUAL_UINT32(2, engine.discoveredCount());

    engine.tick(30);  // discovery window ends -> quiesce toward capture.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));
    engine.tick(35);  // settle elapsed -> capture the first target (ApA, channel 1).
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));
    TEST_ASSERT_EQUAL_UINT8(1, sniffer.currentChannel);

    deliverHandshake(sniffer, kApA, 1);
    engine.tick(36);  // wpa-sec valid -> quiesce toward report+advance.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));
    engine.tick(41);  // settle elapsed -> fire event, advance to ApB.

    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, observer.captured[0].data(), 6);
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));
    TEST_ASSERT_EQUAL_UINT8(6, sniffer.currentChannel);
}

void test_round_robin_visits_every_ap_then_rediscovers(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    sniffer.deliver(buildBeacon(kApC, "Charlie", 11));
    engine.tick(30);  // snapshot 3 targets -> quiesce.

    // Walk each capture window to its timeout (no handshake arrives); record who is captured, in order.
    std::vector<std::array<uint8_t, 6>> order;
    uint32_t now = 35;
    for (int i = 0; i < 3; ++i) {
        engine.tick(now);  // settle elapsed -> start capturing target i.
        TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
        std::array<uint8_t, 6> b{};
        std::memcpy(b.data(), engine.capturingBssid(), 6);
        order.push_back(b);
        now += testConfig().captureWindowMs;
        engine.tick(now);        // capture window times out -> quiesce toward advance.
        now += testConfig().settleMs;
    }
    engine.tick(now);  // after the third target's advance settle -> back to discovery.

    TEST_ASSERT_EQUAL_UINT32(3, order.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[0].data(), 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[1].data(), 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApC, order[2].data(), 6);
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(0, engine.discoveredCount());  // the registry was reset for the new sweep.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());  // no handshake ever arrived.
}

void test_target_with_rejected_channel_is_skipped(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));   // first target, channel 1.
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));   // second target, channel 6.
    sniffer.rejectedChannels.insert(1);               // the radio cannot tune to ApA's channel.
    engine.tick(30);  // snapshot -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> ApA's channel is rejected, so skip to ApB.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));  // never captured ApA off-channel.
    TEST_ASSERT_EQUAL_UINT8(6, sniffer.currentChannel);

    // A handshake for the skipped ApA (were it somehow heard) must never be reported.
    deliverHandshake(sniffer, kApB, 6);
    engine.tick(36);
    engine.tick(41);
    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, observer.captured[0].data(), 6);
}

void test_sink_is_cleared_only_after_the_quiesce_settle(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));  // one AP discovered.
    engine.tick(30);  // snapshot 1 target.
    engine.tick(35);  // capture ApA.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    engine.tick(65);  // capture window (35+30) times out -> quiesce toward re-discovery.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));

    // Mid-quiesce, before the settle (65 + 5 = 70) elapses: the registry still holds its entry and a
    // delivered frame reaches no sink (the router is aimed away), so it is neither recorded nor lost
    // into a half-reset table.
    TEST_ASSERT_EQUAL_UINT32(1, engine.discoveredCount());
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(66);
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(1, engine.discoveredCount());  // not reset yet, and ApB was dropped.

    engine.tick(70);  // settle elapsed -> registry reset, new sweep begins.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(0, engine.discoveredCount());
}

void test_begin_fails_when_sniffer_cannot_start(void) {
    FakeRadioSniffer sniffer;
    sniffer.beginSucceeds = false;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_FALSE(engine.begin(0));
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Idle), static_cast<int>(engine.phase()));
    engine.tick(10);  // ticking an Idle engine is a no-op, never a crash.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Idle), static_cast<int>(engine.phase()));
}

void test_discovery_window_is_wraparound_safe(void) {
    // The appliance runs endlessly, so millis() wraps (~49.7 days) as normal operation. A discovery
    // window whose deadline (now + window) straddles the wrap must not be cut short (ADR-0015 / the
    // ChannelHopper wrap discipline, ADR-0013). Begin so the 4000ms window's deadline wraps to a small
    // value while `now` is still large.
    HuntConfig config = testConfig();
    config.discoverWindowMs = 4000;
    config.dwellMs = 1000000;  // huge: keep the hopper from advancing during this test.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, config);

    const uint32_t base = 0xFFFFFF00u;  // deadline = base + 4000 wraps to 0xEA0.
    TEST_ASSERT_TRUE(engine.begin(base));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(base + 10);  // only 10ms into a 4000ms window — a direct `now >= deadline` fires here.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));

    engine.tick(static_cast<uint32_t>(base + 4000));  // true window elapsed, across the wrap.
    TEST_ASSERT_NOT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
}

void test_quiesce_settle_is_wraparound_safe(void) {
    // The settle is the concurrency-critical deadline: if it collapses to zero at the millis() wrap, a
    // sink is reset while a driver-task onFrame may still be writing it (§4 invariant #11). Enter the
    // quiesce within settleMs of the wrap so quiesceUntil (now + 5) wraps past 0xFFFFFFFF.
    HuntConfig config = testConfig();
    config.discoverWindowMs = 10;
    config.settleMs = 5;
    config.dwellMs = 1000000;
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, config);

    const uint32_t base = 0xFFFFFFF4u;  // discover deadline = base + 10 = 0xFFFFFFFE.
    TEST_ASSERT_TRUE(engine.begin(base));
    engine.tick(0xFFFFFFFEu);  // window elapsed (0 APs) -> enterQuiesce; quiesceUntil = 0xFFFFFFFE+5 wraps to 0x3.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));

    engine.tick(0xFFFFFFFFu);  // only 1ms into a 5ms settle — a direct `now < until` would exit early.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));
    engine.tick(0x2u);  // 4ms elapsed across the wrap — still short of 5ms.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));

    engine.tick(0x3u);  // true 5ms elapsed -> settle done, new sweep begins.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
}

// --- slice-0030: autonomous in-loop deauth, armed by an injected transmitter (ADR-0029) -----------

// Drive an armed engine to the point of capturing kApA on channel 1, then one Capturing tick so the
// first deauth burst has fired. Returns with phase == Capturing. Mirrors the discover→capture walk
// the other tests use, so the deauth behaviour is exercised through the real state machine, not a
// shortcut.
static void driveToCapturing(HuntEngine& engine, FakeRadioSniffer& sniffer) {
    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));  // SSID "Alpha" so the solicit assoc carries it.
    engine.tick(30);  // discovery window ends -> quiesce toward capture.
    engine.tick(35);  // settle elapsed -> capture kApA on channel 1 (arms both injector cadences at t=35).
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
}

static void driveToCapturingWithFirstBurst(HuntEngine& engine, FakeRadioSniffer& sniffer) {
    // Arm deauth explicitly: a non-null transmitter no longer alone arms it (ADR-0110 #5, the §4 #16
    // refinement). A null-transmitter engine stays inert through this helper regardless (the guard).
    engine.setDeauthArmed(true);
    driveToCapturing(engine, sniffer);
    engine.tick(36);  // first Capturing tick: cadence due -> one deauth + disassoc burst.
}

void test_armed_engine_deauths_current_target_broadcast_during_capturing(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);

    driveToCapturingWithFirstBurst(engine, sniffer);

    // One burst = a deauth AND a disassoc frame, both broadcast at the AP being captured.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    TEST_ASSERT_EQUAL_UINT32(2, engine.deauthTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxFail());

    const std::vector<uint8_t>& deauth = tx.frames[0];
    TEST_ASSERT_EQUAL_UINT32(kDeauthFrameLen, deauth.size());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ManagementSubtype::Deauth), deauth[0]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kBroadcastMac, &deauth[4], 6);   // Addr1 destination = broadcast.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &deauth[10], 6);           // Addr2 source = the target BSSID.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &deauth[16], 6);           // Addr3 BSSID = the target BSSID.
}

void test_each_burst_is_a_deauth_and_a_disassoc(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);

    driveToCapturingWithFirstBurst(engine, sniffer);

    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ManagementSubtype::Deauth), tx.frames[0][0]);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(ManagementSubtype::Disassoc), tx.frames[1][0]);
    // The disassoc is broadcast at the same target — differs from the deauth only in the subtype.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kBroadcastMac, &tx.frames[1][4], 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &tx.frames[1][10], 6);
}

void test_deauth_respects_the_cadence_not_one_per_tick(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);

    driveToCapturingWithFirstBurst(engine, sniffer);  // first burst at t=36; next due at 36+10=46.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());

    engine.tick(40);  // within the cadence gap (<46): no new burst — the listen gap for reassociation.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    engine.tick(46);  // cadence elapsed: exactly one more burst (two frames), not one per tick.
    TEST_ASSERT_EQUAL_UINT32(4, tx.count());
}

void test_disarmed_engine_never_transmits(void) {
    // The default-off safety gate (invariant #16): a nullptr transmitter (the ctor default) is a purely
    // passive hunt, even though the helper arms deauth — the transmitter-null guard holds regardless of the
    // arm flags (ADR-0110 #5). This is the property a lost or unarmed shipped unit depends on.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());  // no transmitter.

    driveToCapturingWithFirstBurst(engine, sniffer);
    // Run the rest of the capture window too, so a full Capturing phase is exercised.
    engine.tick(46);
    engine.tick(56);

    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxFail());
}

void test_rejected_frames_count_as_txfail_not_txok(void) {
    // The radio rejecting a raw frame (bypass inactive, interface down) must land in deauthTxFail, not
    // txOk — the on-air verify's heartbeat reads both, and a swapped/dropped fail branch would let a
    // device that transmits nothing report success. FakeRawTransmitter.nextResult=false is that reject.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    tx.nextResult = false;  // the radio refuses every frame.
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);

    driveToCapturingWithFirstBurst(engine, sniffer);  // one burst attempted = deauth + disassoc.

    TEST_ASSERT_EQUAL_UINT32(2, tx.count());          // both frames were handed to the seam,
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk()); // but neither counted as a success,
    TEST_ASSERT_EQUAL_UINT32(2, engine.deauthTxFail()); // both counted as failures.
}

void test_deauth_only_while_capturing_and_stops_once_captured(void) {
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setDeauthArmed(true);  // decoupled arm: a transmitter alone no longer deauths (ADR-0110 #5).

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(10);  // Discovering — the radio is not yet on a target.
    engine.tick(20);
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());  // no deauth outside Capturing.

    engine.tick(30);  // -> quiesce toward capture.
    engine.tick(35);  // -> Capturing kApA.
    engine.tick(36);  // first burst.
    TEST_ASSERT_GREATER_THAN_UINT32(0, engine.deauthTxOk());

    // The handshake arrives: the engine must stop deauthing the instant the capture succeeds.
    deliverHandshake(sniffer, kApA, 1);
    engine.tick(37);  // isWpaSecValid -> quiesce (ReportThenAdvance), no deauth.
    const uint32_t okAtCapture = engine.deauthTxOk();
    engine.tick(42);  // settle -> report + advance; one AP, so back to Discovering.
    engine.tick(43);  // Discovering again — no further deauth.
    engine.tick(44);
    TEST_ASSERT_EQUAL_UINT32(okAtCapture, engine.deauthTxOk());
    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
}

// --- Live-hunt pull snapshot (slice-0034 Scenarios A, B; ADR-0033) ---------------------------------

void test_snapshot_reflects_discovering(void) {
    // While Discovering, the snapshot reports the sweep: phase, the parked channel, and the AP count the
    // HUD's SCAN line shows. Fail-before: without huntSnapshot() this does not compile/return.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(10);
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(20);

    const HuntSnapshot snap = engine.huntSnapshot();
    TEST_ASSERT_EQUAL(static_cast<int>(HuntPhase::Discovering), static_cast<int>(snap.phase));
    TEST_ASSERT_EQUAL_UINT32(2, snap.discovered);
    TEST_ASSERT_EQUAL_UINT8(engine.parkedChannel(), snap.channel);
}

void test_snapshot_reflects_populated_capturing(void) {
    // While Capturing, the snapshot names the target and reports which handshake pieces the collector
    // holds — the HUD's indicator row. Read before the wpa-sec-valid tick so the phase is still Capturing.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(30);  // discovery ends -> quiesce.
    engine.tick(35);  // settle elapsed -> Capturing kApA.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));

    deliverHandshake(sniffer, kApA, 1);  // beacon "Net" + M1 + M2 for the captured target.

    const HuntSnapshot snap = engine.huntSnapshot();
    TEST_ASSERT_EQUAL(static_cast<int>(HuntPhase::Capturing), static_cast<int>(snap.phase));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, snap.bssid, 6);
    TEST_ASSERT_EQUAL_STRING("Net", snap.ssid);
    TEST_ASSERT_TRUE(snap.hasBeacon && snap.hasM1 && snap.hasM2);
    TEST_ASSERT_FALSE(snap.hasM3 || snap.hasM4);
    TEST_ASSERT_EQUAL_UINT8(3, snap.collectedCount());
    // The target's discovery RSSI, bucketed for the HUD glyph (ADR-0116 #5): the beacon was delivered at
    // kDefaultDeliverRssi (-40 dBm) -> the Strong bucket. An ordinary 4-way M1 carries no PMKID KDE.
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Strong), static_cast<int>(snap.rssi));
    TEST_ASSERT_FALSE(snap.hasPmkid);
}

void test_snapshot_rssi_bucket_reflects_the_target_discovery_signal(void) {
    // A weak target (below the ADR-0068 floor) buckets to Weak; a captured-but-weak AP is still captured
    // (deprioritise, never skip), so the snapshot reports its signal while Capturing it.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1), kWeakRssi);  // -85 dBm -> the Weak bucket.
    engine.tick(30);  // discovery ends -> quiesce.
    engine.tick(35);  // the lone (weak) AP is still captured once the strong partition is empty.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));

    const HuntSnapshot snap = engine.huntSnapshot();
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Weak), static_cast<int>(snap.rssi));
}

void test_snapshot_reports_pmkid_on_a_clientless_m1(void) {
    // ADR-0116 #4 / ADR-0110: a held M1 carrying a PMKID KDE lights the HUD's clientless badge. Read before
    // the next tick, which would detect isPmkidValid() and leave Capturing. Fail-before: without
    // snap.hasPmkid = collector_.isPmkidValid() the badge never lights.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(30);
    engine.tick(35);  // Capturing kApA.
    sniffer.deliver(buildBeacon(kApA, "Net", 1));         // a beacon during Capturing (isPmkidValid needs it).
    sniffer.deliver(buildPmkidM1(kApA, kClient, kPmkid));  // a clientless PMKID M1 for the target.

    const HuntSnapshot snap = engine.huntSnapshot();
    TEST_ASSERT_EQUAL(static_cast<int>(HuntPhase::Capturing), static_cast<int>(snap.phase));
    TEST_ASSERT_TRUE(snap.hasBeacon && snap.hasM1);
    TEST_ASSERT_TRUE(snap.hasPmkid);
}

void test_rssi_bucket_maps_dbm_to_coarse_levels(void) {
    // The pure bucketing the engine applies to discovery RSSI (ADR-0116 #5). Boundaries at -55/-67/-78 dBm.
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Strong), static_cast<int>(rssiBucket(-30)));
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Strong), static_cast<int>(rssiBucket(-55)));  // inclusive edge.
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Good), static_cast<int>(rssiBucket(-56)));
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Good), static_cast<int>(rssiBucket(-67)));
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Fair), static_cast<int>(rssiBucket(-68)));
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Fair), static_cast<int>(rssiBucket(-78)));
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Weak), static_cast<int>(rssiBucket(-79)));
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Weak), static_cast<int>(rssiBucket(-100)));
}

void test_snapshot_hides_target_when_not_capturing(void) {
    // Once the engine leaves Capturing, the snapshot must NOT report a stale target — the phase guard
    // restricts the target/flag fields to the Capturing phase. Guards against dropping that guard: the
    // collector still physically holds the just-captured handshake here, so an unguarded read would leak it.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    engine.tick(30);  // discovery ends -> quiesce.
    engine.tick(35);  // Capturing kApA.
    deliverHandshake(sniffer, kApA, 1);  // collector now holds kApA + "Net" + M1 + M2.
    engine.tick(36);  // wpa-sec valid -> enterQuiesce(ReportThenAdvance): phase leaves Capturing.
    TEST_ASSERT_NOT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));

    const HuntSnapshot snap = engine.huntSnapshot();
    const uint8_t zero[6] = {0};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(zero, snap.bssid, 6);        // no stale target,
    TEST_ASSERT_EQUAL_STRING("", snap.ssid);                    // no stale name,
    TEST_ASSERT_FALSE(snap.hasBeacon || snap.hasM1 || snap.hasM2 || snap.hasM3 || snap.hasM4);  // no stale flags.
    TEST_ASSERT_EQUAL_UINT8(0, snap.collectedCount());
    TEST_ASSERT_EQUAL(static_cast<int>(RssiLevel::Unknown), static_cast<int>(snap.rssi));  // no stale signal,
    TEST_ASSERT_FALSE(snap.hasPmkid);                                                       // no stale PMKID badge.
}

// --- Gate B: skip targeting an already-cracked AP (slice-0062 Scenarios A, B, C; ADR-0061 #28) ------

void test_cracked_ap_is_never_targeted_but_uncracked_one_is(void) {
    // Scenario A: X (kApA) is already cracked, Y (kApB) is not, with the lookup set. The engine must
    // skip X in target selection — never tuning to it, capturing it, or deauthing it — and capture Y.
    // Fail-before: without the doStartCapturing skip, X is targeted first and captured too.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeCrackedLookup lookup;
    lookup.markCracked(kApA);
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    engine.setCrackedLookup(lookup);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));  // discovered first (index 0) — cracked.
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));  // discovered second (index 1) — not cracked.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> kApA is cracked, so skip straight to kApB.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));  // never Capturing for kApA.
    TEST_ASSERT_EQUAL_UINT8(6, sniffer.currentChannel);        // never tuned to kApA's channel 1.

    deliverHandshake(sniffer, kApB, 6);
    engine.tick(36);  // wpa-sec valid -> quiesce toward report+advance.
    engine.tick(41);  // settle -> report kApB, advance past the enumeration -> re-discover.

    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, observer.captured[0].data(), 6);  // only kApB, never kApA.
}

void test_with_no_lookup_every_ap_is_targeted(void) {
    // Scenario B: setCrackedLookup never called (nullptr) -> the purely-frame-fed engine of §4 #8/#10;
    // both APs are captured, gate B off. Contrasts Scenario A: kApA (cracked in A) is captured here.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());  // no lookup wired.

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(30);  // discovery ends -> quiesce.

    engine.tick(35);  // capture kApA (not skipped — no lookup).
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));
    deliverHandshake(sniffer, kApA, 1);
    engine.tick(36);
    engine.tick(41);  // report kApA, advance to kApB.
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));
    deliverHandshake(sniffer, kApB, 6);
    engine.tick(42);
    engine.tick(47);  // report kApB.

    TEST_ASSERT_EQUAL_UINT32(2, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, observer.captured[0].data(), 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, observer.captured[1].data(), 6);
}

void test_all_cracked_degrades_to_rediscovery_not_a_spin(void) {
    // Scenario C: every discovered AP is cracked -> the selection loop exhausts and falls through to a
    // fresh discovery sweep (the existing "no capturable target remained" path), never a busy-loop and
    // never a capture. Fail-before: without the skip, the first cracked AP is captured instead.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeCrackedLookup lookup;
    lookup.markCracked(kApA);
    lookup.markCracked(kApB);
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    engine.setCrackedLookup(lookup);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> both targets cracked, so skip all -> re-discover.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(0, engine.discoveredCount());  // registry reset for the new sweep.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());  // nothing was captured.
}

// --- skip-open: never target an open network (slice-0064 Scenarios A, B; ADR-0063 #29) --------------

void test_open_ap_is_never_targeted_but_encrypted_one_is(void) {
    // Scenario A: X (kApA) is open, Y (kApB) is encrypted. Skip-open is always on (no lookup wired), so
    // the engine must skip X in target selection — never tuning to it, capturing it, or deauthing it —
    // and capture Y. Fail-before: without the doStartCapturing isOpen skip, X is targeted first and captured.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Guest", 1, /*encrypted=*/false));  // index 0 — open.
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6, /*encrypted=*/true));   // index 1 — encrypted.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> kApA is open, so skip straight to kApB.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));  // never Capturing for kApA.
    TEST_ASSERT_EQUAL_UINT8(6, sniffer.currentChannel);        // never tuned to kApA's channel 1.

    deliverHandshake(sniffer, kApB, 6);
    engine.tick(36);  // wpa-sec valid -> quiesce toward report+advance.
    engine.tick(41);  // settle -> report kApB, advance past the enumeration -> re-discover.

    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, observer.captured[0].data(), 6);  // only kApB, never kApA.
}

void test_all_open_degrades_to_rediscovery_not_a_spin(void) {
    // Scenario B: every discovered AP is open -> the selection loop exhausts and falls through to a fresh
    // discovery sweep (the existing "no capturable target remained" path), never a busy-loop, never a
    // capture. Fail-before: without the skip, the first open AP is captured instead.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "GuestA", 1, /*encrypted=*/false));
    sniffer.deliver(buildBeacon(kApB, "GuestB", 6, /*encrypted=*/false));
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> both targets open, so skip all -> re-discover.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(0, engine.discoveredCount());  // registry reset for the new sweep.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());  // nothing was captured.
}

// --- Gate C: skip targeting an already-submitted AP (slice-0066 Scenarios A, B; ADR-0065 #30) --------

void test_submitted_ap_is_never_targeted_but_unsubmitted_one_is(void) {
    // Scenario A: X (kApA) is already submitted to wpa-sec, Y (kApB) is not, with the submitted lookup
    // set. The engine must skip X in target selection — never tuning to it, capturing it, or deauthing it
    // — and capture Y. Fail-before: without the doStartCapturing isSubmitted skip, X is targeted first.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeSubmittedLookup lookup;
    lookup.markSubmitted(kApA);
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    engine.setSubmittedLookup(lookup);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));  // discovered first (index 0) — submitted.
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));  // discovered second (index 1) — not submitted.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> kApA is submitted, so skip straight to kApB.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));  // never Capturing for kApA.
    TEST_ASSERT_EQUAL_UINT8(6, sniffer.currentChannel);        // never tuned to kApA's channel 1.

    deliverHandshake(sniffer, kApB, 6);
    engine.tick(36);  // wpa-sec valid -> quiesce toward report+advance.
    engine.tick(41);  // settle -> report kApB, advance past the enumeration -> re-discover.

    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, observer.captured[0].data(), 6);  // only kApB, never kApA.
}

void test_submitted_lookup_wired_but_empty_targets_every_ap(void) {
    // Scenario B (gate-on-knowledge): a submitted lookup is wired but nothing is marked -> gate C skips
    // nothing, both APs are captured. Proves the skip is membership-driven, never an over-eager filter.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeSubmittedLookup lookup;  // wired, but empty.
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    engine.setSubmittedLookup(lookup);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(30);  // discovery ends -> quiesce.

    engine.tick(35);  // capture kApA (not submitted).
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));
    deliverHandshake(sniffer, kApA, 1);
    engine.tick(36);
    engine.tick(41);  // report kApA, advance to kApB.
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));
    deliverHandshake(sniffer, kApB, 6);
    engine.tick(42);
    engine.tick(47);  // report kApB.

    TEST_ASSERT_EQUAL_UINT32(2, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, observer.captured[0].data(), 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, observer.captured[1].data(), 6);
}

void test_all_submitted_degrades_to_rediscovery_not_a_spin(void) {
    // Scenario A fall-through: every discovered AP is already submitted -> the selection loop exhausts and
    // falls through to a fresh discovery sweep, never a busy-loop and never a capture. Fail-before:
    // without the skip, the first submitted AP is captured instead.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeSubmittedLookup lookup;
    lookup.markSubmitted(kApA);
    lookup.markSubmitted(kApB);
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    engine.setSubmittedLookup(lookup);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> both targets submitted, so skip all -> re-discover.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(0, engine.discoveredCount());  // registry reset for the new sweep.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());  // nothing was captured.
}

// --- RSSI-floor target ordering (slice-0069 Scenarios A, B, C; ADR-0068 #31) ------------------------

// Walk `count` capture windows to their timeout (no handshake delivered) and return the order in which the
// engine entered Capturing — the attempt order target selection produced across both floor partitions.
// Mirrors the round-robin walk's cadence; the pass flip happens inside doStartCapturing, needing no extra
// tick, so the same per-target cadence covers it. Expects the engine already snapshotted (post discovery
// tick) and about to leave its first quiesce at @p startMs.
static std::vector<std::array<uint8_t, 6>> recordCaptureAttemptOrder(HuntEngine& engine, uint32_t startMs,
                                                                     int count) {
    std::vector<std::array<uint8_t, 6>> order;
    uint32_t now = startMs;
    const HuntConfig cfg = testConfig();
    for (int i = 0; i < count; ++i) {
        engine.tick(now);  // settle elapsed -> start capturing the next selected target.
        TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
        std::array<uint8_t, 6> b{};
        std::memcpy(b.data(), engine.capturingBssid(), 6);
        order.push_back(b);
        now += cfg.captureWindowMs;
        engine.tick(now);  // window times out -> quiesce toward advance.
        now += cfg.settleMs;
    }
    return order;
}

void test_strong_ap_is_attempted_before_a_weaker_one(void) {
    // Scenario A: W (kApA) is weak (< -80) and discovered first; S (kApB) is strong (>= -80) and discovered
    // second. The floor must attempt the strong partition first, so S is captured before W despite being
    // discovered later — inverting discovery order. Fail-before: without the floor skip, W is attempted
    // first (plain discovery order).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Weak", 1), kWeakRssi);      // index 0 — below the floor.
    sniffer.deliver(buildBeacon(kApB, "Strong", 6), kStrongRssi);  // index 1 — at or above the floor.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 2);
    TEST_ASSERT_EQUAL_UINT32(2, order.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[0].data(), 6);  // strong S first, though discovered later.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[1].data(), 6);  // weak W deprioritised to the second pass.
}

void test_weak_ap_is_still_captured_when_nothing_stronger_remains(void) {
    // Scenario B (deprioritise, never skip): the only discovered AP is weak (< -80). Pass 1 (strong) finds
    // nothing and flips to pass 2, which still attempts the weak AP, so its handshake is captured — no
    // targetable handshake is forfeited. Fail-before: a floor that *skipped* the weak tail (never flipping
    // to pass 2) would re-discover and capture nothing.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Weak", 1), kWeakRssi);  // the only AP, below the floor.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> pass 1 empty, flip to pass 2, capture the weak AP.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));  // the weak AP is attempted, not skipped.

    deliverHandshake(sniffer, kApA, 1);
    engine.tick(36);  // wpa-sec valid -> quiesce toward report+advance.
    engine.tick(41);  // settle -> report the capture.
    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, observer.captured[0].data(), 6);  // the weak handshake landed.
}

void test_discovery_order_is_kept_within_a_partition_no_rssi_sort(void) {
    // Scenario C: S1 (kApA) strong but the weaker of the two strong APs, discovered first; S2 (kApB) strong
    // and stronger, discovered second; W (kApC) weak, third. The attempt order must be S1, S2 (discovery
    // order within the strong partition — NOT strongest-first, which would put S2 before S1), then W (the
    // weak partition). Fail-before: a strongest-first sort would order S2 before S1.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Strong1", 1), kStrongRssi);       // index 0 — strong, the weaker one.
    sniffer.deliver(buildBeacon(kApB, "Strong2", 6), kVeryStrongRssi);   // index 1 — strong, the stronger one.
    sniffer.deliver(buildBeacon(kApC, "Weak", 11), kWeakRssi);           // index 2 — below the floor.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 3);
    TEST_ASSERT_EQUAL_UINT32(3, order.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[0].data(), 6);  // S1 before S2: discovery order, no sort.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[1].data(), 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApC, order[2].data(), 6);  // weak partition last.
}

// --- Never-captured-AP backoff (slice-0071 Scenarios A-D; ADR-0070 #32) -----------------------------

struct CycleAp {
    const uint8_t* bssid;
    int channel;
};

static bool orderContains(const std::vector<std::array<uint8_t, 6>>& order, const uint8_t* bssid) {
    for (const auto& b : order) {
        if (std::memcmp(b.data(), bssid, 6) == 0) return true;
    }
    return false;
}

// Run one full discover -> capture-every-selected-target -> re-discover cycle. Delivers a beacon for each AP
// in `present`, runs discovery to its deadline, then walks every capture window the selection produces,
// delivering a wpa-sec-valid handshake for any attempted target whose bssid is in `productive` (the rest
// time out empty). Returns the bssids that entered Capturing this cycle, in attempt order. Precondition: the
// engine is Discovering with its window based at *now; postcondition: the same, ready for the next cycle.
static std::vector<std::array<uint8_t, 6>> runCycle(HuntEngine& engine, FakeRadioSniffer& sniffer,
                                                    uint32_t& now, const std::vector<CycleAp>& present,
                                                    const std::vector<const uint8_t*>& productive) {
    const HuntConfig cfg = testConfig();
    for (const CycleAp& ap : present) sniffer.deliver(buildBeacon(ap.bssid, "Net", ap.channel));
    now += cfg.discoverWindowMs;
    engine.tick(now);  // discovery deadline -> snapshot (a new enumeration cycle) -> quiesce toward capture.

    std::vector<std::array<uint8_t, 6>> attempted;
    for (;;) {
        now += cfg.settleMs;
        engine.tick(now);  // resolve the quiesce -> Capturing the next target, or Discovering (cycle done).
        if (engine.phase() == HuntEngine::Phase::Discovering) break;
        TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
        std::array<uint8_t, 6> b{};
        std::memcpy(b.data(), engine.capturingBssid(), 6);
        attempted.push_back(b);

        bool isProductive = false;
        for (const uint8_t* p : productive) {
            if (std::memcmp(p, b.data(), 6) == 0) {
                isProductive = true;
                break;
            }
        }
        if (isProductive) {
            deliverHandshake(sniffer, b.data(), sniffer.currentChannel);
            now += 1;
            engine.tick(now);  // wpa-sec valid -> quiesce toward report + advance.
        } else {
            now += cfg.captureWindowMs;
            engine.tick(now);  // window times out -> quiesce toward advance (no report).
        }
    }
    return attempted;
}

void test_never_capturing_ap_is_backed_off_after_the_threshold(void) {
    // Scenario A: kApA beacons every cycle but never completes a handshake; kApB always does. After
    // kBackoffMissThreshold empty windows kApA is skipped in target selection (its windows reclaimed) while
    // kApB is still attempted every cycle. Fail-before: without the backoff skip kApA is attempted forever.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> onlyB = {kApB};
    uint32_t now = 0;

    // The threshold cycles: kApA is attempted (and misses) each time, kApB captured each time.
    for (uint16_t c = 0; c < kBackoffMissThreshold; ++c) {
        const auto order = runCycle(engine, sniffer, now, present, onlyB);
        TEST_ASSERT_TRUE(orderContains(order, kApA));  // still attempted while below the threshold.
        TEST_ASSERT_TRUE(orderContains(order, kApB));
    }
    // The next cycle: kApA has hit the threshold, so it is now skipped; kApB is still attempted.
    const auto afterBackoff = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_FALSE(orderContains(afterBackoff, kApA));  // backed off — its window is reclaimed.
    TEST_ASSERT_TRUE(orderContains(afterBackoff, kApB));
}

void test_backed_off_ap_is_reattempted_after_the_cadence(void) {
    // Scenario B (deprioritise for a cadence, never permanently skip): once kApA is backed off it is skipped
    // for the cadence, then attempted again; the still-empty retry re-suppresses it (one window per cadence).
    // Fail-before: a permanent skip would never re-attempt kApA.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> onlyB = {kApB};
    uint32_t now = 0;

    // Drive kApA into backoff: its horizon is set on the threshold-th miss cycle.
    for (uint16_t c = 0; c < kBackoffMissThreshold; ++c) runCycle(engine, sniffer, now, present, onlyB);

    // Suppressed for the next (kBackoffCadenceCycles - 1) cycles ...
    for (uint32_t c = 0; c < kBackoffCadenceCycles - 1; ++c) {
        const auto order = runCycle(engine, sniffer, now, present, onlyB);
        TEST_ASSERT_FALSE(orderContains(order, kApA));
    }
    // ... re-attempted on the cadence boundary (the single retry window) ...
    const auto retry = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_TRUE(orderContains(retry, kApA));
    // ... and, the retry being empty too, suppressed again the very next cycle (one window per cadence).
    const auto reSuppressed = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_FALSE(orderContains(reSuppressed, kApA));
}

void test_capture_clears_the_backoff_miss_count(void) {
    // Scenario C: kApA accrues misses below the threshold, then captures — which resets its count, so it
    // takes a fresh full threshold of misses to back off again (it is never backed off within this run).
    // Fail-before: without the capture-clear the pre-capture misses persist and kApA backs off early.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> bothProductive = {kApA, kApB};
    const std::vector<const uint8_t*> onlyB = {kApB};
    uint32_t now = 0;

    // Two empty windows for kApA (misses -> 2, one below the threshold of 3) ...
    runCycle(engine, sniffer, now, present, onlyB);
    runCycle(engine, sniffer, now, present, onlyB);
    // ... then a capture, which resets kApA's miss count to zero ...
    const auto captured = runCycle(engine, sniffer, now, present, bothProductive);
    TEST_ASSERT_TRUE(orderContains(captured, kApA));
    // ... so two more empty windows (misses -> 2 again, not 4) still leave it below the threshold: kApA is
    // attempted on the cycle where, without the reset, it would already be backed off.
    runCycle(engine, sniffer, now, present, onlyB);
    const auto stillAttempted = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_TRUE(orderContains(stillAttempted, kApA));
}

void test_productive_hunt_is_never_backed_off(void) {
    // Scenario D (gated on misses): APs that capture within the threshold are never backed off — the pre-ADR
    // target sequence holds. Both APs capture every cycle and both stay attempted well past the
    // threshold+cadence span. Proves backoff is miss-driven, never an over-eager filter.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> both = {kApA, kApB};
    uint32_t now = 0;

    const uint32_t cycles = kBackoffMissThreshold + kBackoffCadenceCycles + 2;
    for (uint32_t c = 0; c < cycles; ++c) {
        const auto order = runCycle(engine, sniffer, now, present, both);
        TEST_ASSERT_TRUE(orderContains(order, kApA));
        TEST_ASSERT_TRUE(orderContains(order, kApB));
    }
}

void test_all_backed_off_degrades_to_rediscovery_not_a_spin(void) {
    // Scenario D fall-through: once every discovered AP is backed off, the selection loop exhausts both floor
    // passes and falls through to a fresh discovery sweep — never a busy-loop, never a capture.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> none = {};
    uint32_t now = 0;

    // Both APs never capture: after the threshold both are backed off.
    for (uint16_t c = 0; c < kBackoffMissThreshold; ++c) {
        const auto order = runCycle(engine, sniffer, now, present, none);
        TEST_ASSERT_EQUAL_UINT32(2, order.size());  // both still attempted while below the threshold.
    }
    // The next cycle: both backed off -> selection skips all -> re-discovery, no capture, no spin.
    const auto afterBackoff = runCycle(engine, sniffer, now, present, none);
    TEST_ASSERT_EQUAL_UINT32(0, afterBackoff.size());  // nothing attempted.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
}

// --- Clientless-PMKID engine integration (slice-0112; ADR-0110) ------------------------------------

void test_pmkid_m1_ends_the_window_reports_once_and_advances(void) {
    // A clientless-PMKID M1 (beacon + an M1 carrying a PMKID KDE, no M2) is a terminal capture (ADR-0110
    // #1): the window ends, the handshake is reported once through the observer, and the engine advances —
    // via the same ReportThenAdvance resume a 4-way takes, which also clears the AP's backoff miss count
    // (ADR-0070 #32), so DoD scenario 3's backoff-clear follows by construction. Fail-before: without the
    // isPmkidValid terminal the window runs to timeout (AdvanceNoReport) and reports nothing.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(30);  // discovery ends -> quiesce toward capture.
    engine.tick(35);  // capture kApA.
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));

    // The collector (not the discovery registry) must see the beacon + PMKID M1 during this window.
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildPmkidM1(kApA, kClient, kPmkid));
    engine.tick(36);  // isPmkidValid -> quiesce toward report + advance (not a timeout).
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Quiescing), static_cast<int>(engine.phase()));
    engine.tick(41);  // settle -> report kApA once, advance to kApB.

    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, observer.captured[0].data(), 6);
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));  // advanced to the next target.
}

void test_solicit_armed_engine_sends_auth_then_assoc_on_cadence(void) {
    // The solicit injector (ADR-0110 #2): on a due cadence it sends an open-auth, then the association
    // request an inter-frame gap later (two-phase, non-blocking), then repeats on the solicit interval.
    // Deauth is NOT armed here, so this also proves the two arms are independent (ADR-0110 #5).
    // Fail-before: with no solicit injector nothing is transmitted at all.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setSolicitArmed(true);

    driveToCapturing(engine, sniffer);  // Capturing kApA on ch1, SSID "Alpha"; solicitDue armed at t=35.

    engine.tick(36);  // cadence due (>=35) -> open-auth; assoc armed for 36 + 5 = 41.
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());
    TEST_ASSERT_EQUAL_UINT32(1, engine.solicitTxOk());
    TEST_ASSERT_EQUAL_UINT8(kFcAuth, tx.frames[0][0]);
    TEST_ASSERT_EQUAL_UINT32(kSolicitAuthFrameLen, tx.frames[0].size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &tx.frames[0][4], 6);                    // addr1 = the AP.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(defaultSolicitStaMac(), &tx.frames[0][10], 6); // addr2 = spoofed STA.
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());  // deauth never fired (its arm is off).

    engine.tick(39);  // within the inter-frame gap (<41): the assoc is not yet sent.
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());

    engine.tick(41);  // gap elapsed -> association request; next cadence armed for 41 + 20 = 61.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    TEST_ASSERT_EQUAL_UINT8(kFcAssocReq, tx.frames[1][0]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &tx.frames[1][4], 6);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(defaultSolicitStaMac(), &tx.frames[1][10], 6);
    // The association carries the target SSID "Alpha": element tag 0x00, length 5, then the name, at
    // offset 24 (header) + 2 (capability) + 2 (listen interval) = 28.
    TEST_ASSERT_EQUAL_UINT8(0x00, tx.frames[1][28]);
    TEST_ASSERT_EQUAL_UINT8(5, tx.frames[1][29]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY("Alpha", &tx.frames[1][30], 5);

    engine.tick(45);  // within the next cadence gap (<61): nothing.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    engine.tick(61);  // next cadence due -> the next burst's open-auth.
    TEST_ASSERT_EQUAL_UINT32(3, tx.count());
    TEST_ASSERT_EQUAL_UINT8(kFcAuth, tx.frames[2][0]);
}

void test_solicit_stops_on_pmkid_capture(void) {
    // The injector must stop the instant a PMKID lands: the Capturing branch takes the terminal path and
    // never reaches the injectors (ADR-0110 #2 stop-on-PMKID). A pending assoc is dropped, not sent.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setSolicitArmed(true);

    driveToCapturing(engine, sniffer);
    engine.tick(36);  // first open-auth; assoc pending for t=41.
    const uint32_t txAtCapture = tx.count();
    TEST_ASSERT_GREATER_THAN_UINT32(0, txAtCapture);

    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildPmkidM1(kApA, kClient, kPmkid));
    engine.tick(41);  // isPmkidValid wins over the pending assoc -> quiesce, no solicit frame this tick.
    engine.tick(46);  // settle -> report + advance (one AP -> re-discover).
    engine.tick(47);
    engine.tick(48);

    TEST_ASSERT_EQUAL_UINT32(txAtCapture, tx.count());   // nothing transmitted after the PMKID landed,
    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());  // and the PMKID was reported.
}

void test_solicit_armed_only_transmits_solicit_not_deauth(void) {
    // Independent arms (ADR-0110 #5): solicit on, deauth off -> solicit frames, zero deauth.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setSolicitArmed(true);

    driveToCapturing(engine, sniffer);
    engine.tick(36);  // open-auth.
    engine.tick(41);  // assoc.
    TEST_ASSERT_GREATER_THAN_UINT32(0, engine.solicitTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxFail());
}

void test_deauth_armed_only_transmits_deauth_not_solicit(void) {
    // Independent arms (ADR-0110 #5): deauth on, solicit off -> deauth frames, zero solicit.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setDeauthArmed(true);

    driveToCapturing(engine, sniffer);
    engine.tick(36);  // deauth burst.
    engine.tick(41);
    TEST_ASSERT_GREATER_THAN_UINT32(0, engine.deauthTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.solicitTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.solicitTxFail());
}

void test_transmitter_present_but_unarmed_transmits_nothing(void) {
    // The §4 #16 refinement (ADR-0110 #5): a non-null transmitter alone arms NOTHING; neither arm is set.
    // Fail-before: the pre-0110 engine deauthed whenever a transmitter was present.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);  // no arm set.

    driveToCapturing(engine, sniffer);
    engine.tick(36);
    engine.tick(41);
    engine.tick(46);
    TEST_ASSERT_EQUAL_UINT32(0, tx.count());
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.solicitTxOk());
}

void test_solicit_rejected_frames_count_as_fail(void) {
    // A refused solicit frame lands in solicitTxFail, never silently vanishes or counts as a success (§3).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    tx.nextResult = false;  // the radio refuses every frame.
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setSolicitArmed(true);

    driveToCapturing(engine, sniffer);
    engine.tick(36);  // open-auth attempted -> refused.
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());
    TEST_ASSERT_EQUAL_UINT32(0, engine.solicitTxOk());
    TEST_ASSERT_EQUAL_UINT32(1, engine.solicitTxFail());
}

// --- PMF-aware deauth suppression (slice-0127; ADR-0126) -------------------------------------------

void test_deauth_suppressed_on_pmf_required_target_but_still_captured(void) {
    // A PMF-Required AP drops our unprotected spoofed deauth, so the burst is wasted airtime (ADR-0126). With
    // deauth armed and the target PMF-Required, the engine sends NO deauth, yet still targets the AP for
    // passive capture. Fail-before: without the suppression the armed engine deauths every target.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setDeauthArmed(true);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(sapper_test::withRsnPmf(buildBeacon(kApA, "Modern", 1), sapper_test::RsnPmf::Required));
    engine.tick(30);  // discovery ends -> quiesce toward capture.
    engine.tick(35);  // capture kApA (PMF-Required) — still targeted, not skipped.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));  // targeted for passive capture.

    engine.tick(36);  // a Capturing tick: the deauth cadence is due, but PMF-Required suppresses the burst.
    engine.tick(46);  // the next cadence boundary — still suppressed.
    TEST_ASSERT_EQUAL_UINT32(0, tx.count());            // nothing was handed to the seam,
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());   // no deauth landed,
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxFail()); // and none counted as a fail (suppressed, not refused).
}

void test_deauth_still_fires_on_a_non_pmf_required_target(void) {
    // The suppression is PMF-gated, never a blanket disarm: a PMF-Capable (MFPC-only) AP does not require PMF,
    // so an unprotected deauth still lands there and the armed engine deauths it as before (ADR-0126).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setDeauthArmed(true);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(sapper_test::withRsnPmf(buildBeacon(kApA, "Capable", 1), sapper_test::RsnPmf::Capable));
    engine.tick(30);
    engine.tick(35);  // capture kApA (PMF-Capable, not required).
    engine.tick(36);  // cadence due -> a deauth + disassoc burst, as for any non-PMF-Required target.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    TEST_ASSERT_EQUAL_UINT32(2, engine.deauthTxOk());
}

void test_pmf_required_target_still_solicited_the_degraded_route(void) {
    // The locked fall-to-solicit route (ADR-0126 / adversary:ADR-0153): PMKID solicitation is a data-frame
    // exchange 802.11w does not protect, so a PMF-Required target that suppresses deauth is still solicited
    // when the solicit arm is set. Fail-before: a blanket PMF skip would stop soliciting the AP too.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setDeauthArmed(true);   // armed, but PMF-Required will suppress it,
    engine.setSolicitArmed(true);  // while the PMF-exempt solicit still runs.

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(sapper_test::withRsnPmf(buildBeacon(kApA, "Modern", 1), sapper_test::RsnPmf::Required));
    engine.tick(30);
    engine.tick(35);  // capture kApA (PMF-Required).
    engine.tick(36);  // open-auth fires (solicit); deauth suppressed.
    engine.tick(41);  // association request fires (solicit).
    TEST_ASSERT_GREATER_THAN_UINT32(0, engine.solicitTxOk());  // solicited despite PMF — the degraded route,
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());          // but never deauthed.
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_discovers_then_captures_then_advances);
    RUN_TEST(test_discovery_window_is_wraparound_safe);
    RUN_TEST(test_quiesce_settle_is_wraparound_safe);
    RUN_TEST(test_round_robin_visits_every_ap_then_rediscovers);
    RUN_TEST(test_target_with_rejected_channel_is_skipped);
    RUN_TEST(test_sink_is_cleared_only_after_the_quiesce_settle);
    RUN_TEST(test_begin_fails_when_sniffer_cannot_start);
    RUN_TEST(test_armed_engine_deauths_current_target_broadcast_during_capturing);
    RUN_TEST(test_each_burst_is_a_deauth_and_a_disassoc);
    RUN_TEST(test_deauth_respects_the_cadence_not_one_per_tick);
    RUN_TEST(test_disarmed_engine_never_transmits);
    RUN_TEST(test_rejected_frames_count_as_txfail_not_txok);
    RUN_TEST(test_deauth_only_while_capturing_and_stops_once_captured);
    RUN_TEST(test_snapshot_reflects_discovering);
    RUN_TEST(test_snapshot_reflects_populated_capturing);
    RUN_TEST(test_snapshot_hides_target_when_not_capturing);
    RUN_TEST(test_snapshot_rssi_bucket_reflects_the_target_discovery_signal);
    RUN_TEST(test_snapshot_reports_pmkid_on_a_clientless_m1);
    RUN_TEST(test_rssi_bucket_maps_dbm_to_coarse_levels);
    RUN_TEST(test_cracked_ap_is_never_targeted_but_uncracked_one_is);
    RUN_TEST(test_with_no_lookup_every_ap_is_targeted);
    RUN_TEST(test_all_cracked_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_open_ap_is_never_targeted_but_encrypted_one_is);
    RUN_TEST(test_all_open_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_submitted_ap_is_never_targeted_but_unsubmitted_one_is);
    RUN_TEST(test_submitted_lookup_wired_but_empty_targets_every_ap);
    RUN_TEST(test_all_submitted_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_strong_ap_is_attempted_before_a_weaker_one);
    RUN_TEST(test_weak_ap_is_still_captured_when_nothing_stronger_remains);
    RUN_TEST(test_discovery_order_is_kept_within_a_partition_no_rssi_sort);
    RUN_TEST(test_never_capturing_ap_is_backed_off_after_the_threshold);
    RUN_TEST(test_backed_off_ap_is_reattempted_after_the_cadence);
    RUN_TEST(test_capture_clears_the_backoff_miss_count);
    RUN_TEST(test_productive_hunt_is_never_backed_off);
    RUN_TEST(test_all_backed_off_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_pmkid_m1_ends_the_window_reports_once_and_advances);
    RUN_TEST(test_solicit_armed_engine_sends_auth_then_assoc_on_cadence);
    RUN_TEST(test_solicit_stops_on_pmkid_capture);
    RUN_TEST(test_solicit_armed_only_transmits_solicit_not_deauth);
    RUN_TEST(test_deauth_armed_only_transmits_deauth_not_solicit);
    RUN_TEST(test_transmitter_present_but_unarmed_transmits_nothing);
    RUN_TEST(test_solicit_rejected_frames_count_as_fail);
    RUN_TEST(test_deauth_suppressed_on_pmf_required_target_but_still_captured);
    RUN_TEST(test_deauth_still_fires_on_a_non_pmf_required_target);
    RUN_TEST(test_pmf_required_target_still_solicited_the_degraded_route);
    return UNITY_END();
}
