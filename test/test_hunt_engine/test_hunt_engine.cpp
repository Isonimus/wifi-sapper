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
#include "net/qos_null.h"  // kQosNullFrameLen: assert the QoS-Null stimulation frames (ADR-0132).
#include "net/btm.h"  // kBtmFrameLen: assert the BTM steering frames (ADR-0134).
#include "net/submitted_lookup.h"

#include "../support/fake_radio_sniffer.h"
#include "../support/fake_raw_transmitter.h"
#include "../support/frame_builders.h"

using namespace sapper;
using sapper_test::buildBeacon;
using sapper_test::buildDataFrame;
using sapper_test::buildEapol;
using sapper_test::buildPmkidM1;
using sapper_test::FakeRadioSniffer;
using sapper_test::FakeRawTransmitter;
using sapper_test::RsnPmf;
using sapper_test::withRsnPmf;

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

// Distinct signal levels for the composite-score ordering tests (ADR-0130): the score orders strongest
// first, so these three rank kVeryStrongRssi > kStrongRssi > kWeakRssi. The default deliver() rssi
// (kDefaultDeliverRssi, -40) sits between, so every other test's equal-RSSI APs tie on the base term and
// keep their discovery-order sequence (a tie resolves to the first-found maximum).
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
    c.qosNullIntervalMs = 15;    // short QoS-Null cadence so a burst-then-gap is visible within a window.
    c.qosNullBurstFrames = 4;    // small even burst so the per-burst frame count is easy to assert.
    c.btmInitialDelayMs = 2;     // short BTM delay so the one-shot is reachable (and its delay testable) in a window.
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

// --- slice-0142: post-M1/M3 deauth pause protecting the induced four-way (ADR-0141, §4 #58) --------

// A config with a captured window long enough to outlast the pause, a short deauth cadence, and a small
// pause window, so the suppress-then-resume sequence is reachable in a deterministic tick timeline.
static HuntConfig pauseConfig(uint32_t postM1ListenMs) {
    HuntConfig c = testConfig();
    c.captureWindowMs = 100;  // outlast the pause so resume is observable before the window ends.
    c.deauthIntervalMs = 10;
    c.postM1ListenMs = postM1ListenMs;
    return c;
}

void test_an_inbound_m1_pauses_then_resumes_the_deauth_burst(void) {
    // DoD scenario 1: an M1 for the target, arriving after the first burst, suppresses the next
    // cadence-due burst for postM1ListenMs (our own burst would otherwise kick the client in the M1->M2
    // gap and nullify the exchange the deauth induced), then the cadence resumes once the window elapses.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, pauseConfig(20), &tx);

    driveToCapturingWithFirstBurst(engine, sniffer);  // first burst at t=36; next cadence due at 46.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());

    // An M1 for the target lands mid-window (a plain M1: beacon + M1 is neither wpa-sec- nor PMKID-valid,
    // so Capturing continues). It bumps the collector's inFlightMsgSeq().
    sniffer.deliver(buildEapol(kApA, kClient, sapper_test::kKeyInfoM1, true));

    engine.tick(46);  // cadence is due, but the M1 edge arms the pause (until 46+20=66): no burst fires.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    engine.tick(50);  // still inside the listen window: still no burst.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());

    engine.tick(66);  // the listen window has elapsed and the cadence is still due: one burst resumes.
    TEST_ASSERT_EQUAL_UINT32(4, tx.count());
    TEST_ASSERT_EQUAL_UINT32(4, engine.deauthTxOk());
}

void test_an_inbound_m3_also_arms_the_deauth_pause(void) {
    // ADR-0141: M3 means the four-way is still in flight, so it arms the pause exactly as M1 does — a
    // stray deauth now would sever it just as in the M1->M2 gap.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, pauseConfig(20), &tx);

    driveToCapturingWithFirstBurst(engine, sniffer);  // first burst at t=36; next due at 46.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());

    sniffer.deliver(buildEapol(kApA, kClient, sapper_test::kKeyInfoM3, true));  // M3 arrives.

    engine.tick(46);  // cadence due, but the M3 edge armed the pause: suppressed.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    engine.tick(66);  // pause elapsed: the burst resumes.
    TEST_ASSERT_EQUAL_UINT32(4, tx.count());
}

void test_no_deauth_pause_carries_across_a_retarget(void) {
    // DoD scenario 3: an M1 seen under target A (which arms A's pause) must not suppress target B's first
    // burst after the hunt advances — pauseDeauthUntil_/lastInFlightMsgSeq_ reset at retarget, synchronised
    // with collector_.retarget() zeroing the counter. A long pause makes a leaked pause unmistakable.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntConfig cfg = pauseConfig(1000);  // a pause far longer than any window: if it carried, B is silent.
    cfg.captureWindowMs = 40;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, cfg, &tx);
    engine.setDeauthArmed(true);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 1));
    engine.tick(30);  // discovery ends -> quiesce.
    engine.tick(35);  // -> capture A (equal RSSI, first-found) on ch1; cadences armed at t=35.
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));

    engine.tick(36);  // A's first burst.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());
    sniffer.deliver(buildEapol(kApA, kClient, sapper_test::kKeyInfoM1, true));  // an M1 under A.
    engine.tick(46);  // arms A's (long) pause; A stays silent for the rest of its window.
    TEST_ASSERT_EQUAL_UINT32(2, tx.count());

    engine.tick(75);  // A's window (35+40) ends -> quiesce (AdvanceNoReport: no valid capture).
    engine.tick(80);  // settle -> advance to B on ch1; B's cadences re-armed, pause reset at t=80.
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));

    engine.tick(81);  // B's first burst must fire: A's stale M1 does not carry the pause over.
    TEST_ASSERT_EQUAL_UINT32(4, tx.count());
}

void test_a_solicited_m1_does_not_pause_deauth(void) {
    // ADR-0141 (the spoofed-STA distinction): with deauth AND solicit co-armed (a supported combo, §4
    // #47), an M1 the solicit itself elicited (addressed to our spoofed STA) must NOT pause deauth — else
    // each solicited M1 re-arms the pause every cadence and starves the deauth burst for the whole window
    // (solicitIntervalMs == postM1ListenMs by default). Deliver such an M1 mid-capture and confirm the next
    // cadence-due deauth burst still fires. deauthTxOk() isolates deauth from the solicit frames.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, pauseConfig(20), &tx);
    engine.setDeauthArmed(true);
    engine.setSolicitArmed(true);

    driveToCapturing(engine, sniffer);  // Capturing kApA; both cadences armed at t=35.
    engine.tick(36);                    // first deauth burst (+ a solicit auth, counted separately).
    TEST_ASSERT_EQUAL_UINT32(2, engine.deauthTxOk());

    // The AP answers our solicited association with an M1 to our spoofed STA — a message WE elicited.
    sniffer.deliver(buildEapol(kApA, defaultSolicitStaMac(), sapper_test::kKeyInfoM1, true));

    engine.tick(46);  // the solicited M1 did not arm the pause, so the cadence-due deauth burst fires.
    TEST_ASSERT_EQUAL_UINT32(4, engine.deauthTxOk());
}

void test_pmf_suppression_and_the_pause_coexist(void) {
    // ADR-0141 interaction: on a PMF-Required target deauth is already suppressed outright (ADR-0126 #53),
    // so neither the PMF early return nor the pause early return masks the other — the target transmits no
    // deauth regardless of an inbound M1.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, pauseConfig(20), &tx);
    engine.setDeauthArmed(true);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(withRsnPmf(buildBeacon(kApA, "Alpha", 1), RsnPmf::Required));  // PMF-Required target.
    engine.tick(30);
    engine.tick(35);  // capture the PMF-Required AP.
    engine.tick(36);  // would-be first burst: PMF suppresses it.
    sniffer.deliver(buildEapol(kApA, kClient, sapper_test::kKeyInfoM1, true));
    engine.tick(46);
    engine.tick(66);
    TEST_ASSERT_EQUAL_UINT32(0, tx.count());  // never any deauth on a PMF-Required target.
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

// --- target-exhaustion snapshot flag (slice-0145, ADR-0033/ADR-0116) --------------------------------

void test_snapshot_reports_targets_exhausted_when_all_filtered(void) {
    // slice-0145 DoD scenario 1: every discovered AP is cracked, so selection finds no eligible candidate
    // and falls through to re-discovery; the snapshot reports targetsExhausted so the HUD can warn the
    // operator the board scans by design, not by hang. Fail-before: the field does not exist pre-slice.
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
    engine.tick(35);  // settle elapsed -> both cracked, no eligible target -> re-discover, exhausted.

    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(engine.huntSnapshot().targetsExhausted);
}

void test_normal_end_of_cycle_rediscovery_is_not_exhaustion(void) {
    // slice-0145 DoD scenario 2: two uncracked APs are each captured this cycle (so rehabilitated -
    // uncooled - by ADR-0130's capture-clears-the-cooldown), then the cycle re-discovers because both are
    // already attempted-this-cycle. Eligible APs remain, so this is ordinary cycling, NOT exhaustion: the
    // flag stays false. It is also false while a target is being captured (a target was selectable).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));
    engine.tick(30);  // discovery ends -> quiesce.
    engine.tick(35);  // settle elapsed -> capturing the first target.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_FALSE(engine.huntSnapshot().targetsExhausted);  // a target was selectable -> not exhausted.

    // Capture the first target, advance, capture the second, advance -> end-of-cycle re-discovery.
    deliverHandshake(sniffer, engine.capturingBssid(), sniffer.currentChannel);
    engine.tick(36);  // valid -> quiesce toward report+advance.
    engine.tick(41);  // settle -> report, advance to the second target.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    deliverHandshake(sniffer, engine.capturingBssid(), sniffer.currentChannel);
    engine.tick(42);  // valid -> quiesce toward report+advance.
    engine.tick(47);  // settle -> report, advance -> both attempted, both uncooled -> re-discover.

    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(2, observer.captured.size());  // both captured.
    TEST_ASSERT_FALSE(engine.huntSnapshot().targetsExhausted);  // eligible APs remain -> not a hang warning.
}

void test_an_empty_sweep_clears_a_prior_exhaustion(void) {
    // slice-0145 regression: targetsExhausted is scoped to a NON-EMPTY pool that is all-filtered. A later
    // sweep that discovers zero APs resumes straight to Discovering (Resume::Discovering) and never reaches
    // doStartCapturing, so a prior all-cracked cycle's `true` must not persist into the empty-pool cycle.
    // Fail-before: without the targetCount_==0 clear, the flag stays true from the exhausted cycle.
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
    engine.tick(30);  // discovery ends -> quiesce.
    engine.tick(35);  // both cracked -> exhausted true, re-discover (phaseDeadline 35 + 30 = 65).
    TEST_ASSERT_TRUE(engine.huntSnapshot().targetsExhausted);

    // The next sweep finds nothing (no beacons delivered): targetCount_ becomes 0 at the deadline.
    engine.tick(65);  // empty sweep -> Resume::Discovering, exhausted must be cleared (empty != exhausted).
    TEST_ASSERT_FALSE(engine.huntSnapshot().targetsExhausted);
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

// --- skip-hidden: never target a hidden-SSID network (ADR-0146 #60) ---------------------------------

void test_hidden_ssid_ap_is_never_targeted_but_named_one_is(void) {
    // A hidden AP (empty beacon SSID) is uncrackable by both backends (no ESSID), so the engine skips it in
    // target selection like an open AP and captures the named one. Fail-before: without the isSelectable
    // empty-ssid skip, the hidden kApA is targeted first.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "", 1));         // index 0 — hidden (empty SSID), encrypted.
    sniffer.deliver(buildBeacon(kApB, "Bravo", 6));    // index 1 — named.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> kApA is hidden, so skip straight to kApB.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApB));  // never Capturing for the hidden kApA.
    TEST_ASSERT_EQUAL_UINT8(6, sniffer.currentChannel);        // never tuned to kApA's channel 1.
}

void test_all_hidden_degrades_to_rediscovery_not_a_spin(void) {
    // Every discovered AP is hidden -> selection exhausts and re-discovers, never a spin or a capture.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "", 1));
    sniffer.deliver(buildBeacon(kApB, "", 6));
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> both hidden, so skip all -> re-discover.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
    TEST_ASSERT_EQUAL_UINT32(0, engine.discoveredCount());  // registry reset for the new sweep.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());  // nothing was captured.
}

void test_a_named_ap_with_a_malformed_first_beacon_is_still_targeted(void) {
    // ADR-0146 fail-toward-capturing: the hidden skip keys on the confirmed-hidden flag (a parsed zero-length
    // SSID), NOT an empty ssid. A real AP whose first-sighting beacon is malformed/truncated records an empty
    // ssid but ssidHidden=false, so it must still be targeted (the registry is first-sighting-immutable, so a
    // later clean beacon cannot refresh the name — only the capture dwell's re-parse recovers it). Fail-before
    // (the empty-ssid skip): this AP would be wrongly skipped as hidden for the whole cycle.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    std::vector<uint8_t> truncated = buildBeacon(kApA, "RealName", 1);
    truncated.resize(36);  // header + fixed body only: no SSID IE -> beaconSsid=false -> ssidHidden=false.
    sniffer.deliver(truncated);
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle -> kApA is not confirmed-hidden, so it IS targeted (not skipped).
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));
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

// --- Composite-score target ordering (slice-0131 Scenarios A-D; ADR-0130 #54) -----------------------

// Walk `count` capture windows to their timeout (no handshake delivered) and return the order in which the
// engine entered Capturing — the attempt order target selection produced. Expects the engine already
// snapshotted (post discovery tick) and about to leave its first quiesce at @p startMs.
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

void test_stronger_ap_is_attempted_before_a_weaker_one(void) {
    // Scenario A: W (kApA) is the weaker signal and discovered first; S (kApB) is stronger and discovered
    // second. The composite score orders by RSSI (base = rssi + 100), so S outscores W and is attempted
    // first despite being discovered later. Fail-before (plain discovery order): W first.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Weak", 1), kWeakRssi);      // index 0 — weaker.
    sniffer.deliver(buildBeacon(kApB, "Strong", 6), kStrongRssi);  // index 1 — stronger.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 2);
    TEST_ASSERT_EQUAL_UINT32(2, order.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[0].data(), 6);  // stronger S first, though discovered later.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[1].data(), 6);  // weaker W deprioritised, still attempted.
}

void test_a_lone_weak_ap_is_still_captured_deprioritise_never_skip(void) {
    // Scenario B (deprioritise, never skip — ADR-0068's retained principle): the only discovered AP is weak.
    // It is the maximum-scoring candidate (the only one), so it is attempted and its handshake captured — no
    // targetable handshake is forfeited by a low score. Fail-before: a mechanism that *skipped* a weak AP
    // would re-discover and capture nothing.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Weak", 1), kWeakRssi);  // the only AP, a weak signal.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    engine.tick(35);  // settle elapsed -> the lone weak AP is the max, attempted.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
    TEST_ASSERT_TRUE(bssidIs(engine.capturingBssid(), kApA));  // the weak AP is attempted, not skipped.

    deliverHandshake(sniffer, kApA, 1);
    engine.tick(36);  // wpa-sec valid -> quiesce toward report+advance.
    engine.tick(41);  // settle -> report the capture.
    TEST_ASSERT_EQUAL_UINT32(1, observer.captured.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, observer.captured[0].data(), 6);  // the weak handshake landed.
}

void test_targets_are_rssi_ordered_strongest_first(void) {
    // Scenario C (the supersession of ADR-0068 #31): three APs of distinct signal, strongest discovered
    // last. The composite score sorts them strongest-first — S2 (very strong, idx1), S1 (strong, idx0), W
    // (weak, idx2) — which INVERTS the superseded floor's "discovery order within a partition, no RSSI
    // sort". Fail-before (the old floor): S1 before S2 (discovery order).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Strong1", 1), kStrongRssi);       // index 0 — strong.
    sniffer.deliver(buildBeacon(kApB, "Strong2", 6), kVeryStrongRssi);   // index 1 — the strongest.
    sniffer.deliver(buildBeacon(kApC, "Weak", 11), kWeakRssi);           // index 2 — the weakest.
    engine.tick(30);  // discovery ends -> quiesce toward capture.

    const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 3);
    TEST_ASSERT_EQUAL_UINT32(3, order.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[0].data(), 6);  // S2 first: strongest, though discovered second.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[1].data(), 6);  // S1 next.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApC, order[2].data(), 6);  // weak last.
}

void test_client_observed_ap_is_attempted_before_a_beacon_only_ap_of_equal_signal(void) {
    // Scenario D (client-presence boost, ADR-0128 consumer): two APs of equal signal; kApB has an observed
    // client (a data frame heard this sweep), kApA does not. With deauth armed the client AP scores +15 and
    // is attempted first, inverting discovery order. Fail-before (no boost): equal score -> discovery order
    // (kApA first). The boost weights deauth productivity only, so deauth is armed here.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    engine.setDeauthArmed(true);  // the client boost applies only when deauth is armed (score reads the arm).

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "NoClient", 1));   // index 0 — beacon only, default (equal) RSSI.
    sniffer.deliver(buildBeacon(kApB, "HasClient", 6));  // index 1 — equal RSSI, but a client is seen below.
    sniffer.deliver(buildDataFrame(kApB, kClient, /*fromAp=*/false));  // a station exchanges data with kApB.
    engine.tick(30);  // discovery ends -> quiesce toward capture.
    TEST_ASSERT_EQUAL_UINT32(1, registry.clientCount(1));  // the client was counted on kApB (index 1).

    const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 2);
    TEST_ASSERT_EQUAL_UINT32(2, order.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[0].data(), 6);  // the client AP first (boosted).
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[1].data(), 6);  // the beacon-only AP next, still attempted.
}

void test_pmf_required_ap_is_deprioritised_only_when_deauth_is_the_sole_lever(void) {
    // Scenario D (PMF deauth-only demote): two APs of equal signal; kApA (idx0) is PMF-Required, kApB (idx1)
    // is not. With deauth the sole armed lever, kApA is demoted -20 and attempted after kApB, inverting
    // discovery order. With solicit also armed the demote is withheld (the PMKID solicit is PMF-exempt), so
    // the order reverts to discovery (kApA first). Fail-before: discovery order regardless of PMF.
    {
        FakeRadioSniffer sniffer;
        RecordingObserver observer;
        ApRegistry registry;
        HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
        engine.setDeauthArmed(true);  // deauth is the only lever: the demote applies.

        TEST_ASSERT_TRUE(engine.begin(0));
        sniffer.deliver(withRsnPmf(buildBeacon(kApA, "Pmf", 1), RsnPmf::Required));  // idx0 — PMF-Required.
        sniffer.deliver(buildBeacon(kApB, "Plain", 6));                               // idx1 — not PMF.
        engine.tick(30);

        const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 2);
        TEST_ASSERT_EQUAL_UINT32(2, order.size());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[0].data(), 6);  // non-PMF first (PMF AP demoted).
        TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[1].data(), 6);  // PMF AP still attempted, just later.
    }
    {
        FakeRadioSniffer sniffer;
        RecordingObserver observer;
        ApRegistry registry;
        HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
        engine.setDeauthArmed(true);
        engine.setSolicitArmed(true);  // solicit armed too: the PMF demote is withheld (PMF-exempt path).

        TEST_ASSERT_TRUE(engine.begin(0));
        sniffer.deliver(withRsnPmf(buildBeacon(kApA, "Pmf", 1), RsnPmf::Required));  // idx0 — PMF-Required.
        sniffer.deliver(buildBeacon(kApB, "Plain", 6));                               // idx1 — not PMF.
        engine.tick(30);

        const std::vector<std::array<uint8_t, 6>> order = recordCaptureAttemptOrder(engine, 35, 2);
        TEST_ASSERT_EQUAL_UINT32(2, order.size());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, order[0].data(), 6);  // no demote: discovery order restored.
        TEST_ASSERT_EQUAL_UINT8_ARRAY(kApB, order[1].data(), 6);
    }
}

// --- Exponential backoff (slice-0131 Scenarios E-G; ADR-0130 #54) -----------------------------------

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
// The caller advances `now` by a cooldown span between calls to cross (or stay inside) an AP's backoff.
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

void test_an_empty_window_suppresses_the_ap_until_its_cooldown_expires(void) {
    // Scenario E: kApA never captures, kApB always does. One empty window puts kApA in cooldown, so the very
    // next cycle (no time passed beyond the cycle itself, well under the 60 s base cooldown) skips it; kApB
    // is still attempted. Once the base cooldown has elapsed kApA is re-attempted. Fail-before: without the
    // cooldown kApA is attempted every cycle forever.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> onlyB = {kApB};
    uint32_t now = 0;

    const auto first = runCycle(engine, sniffer, now, present, onlyB);  // kApA misses -> cooldown set.
    TEST_ASSERT_TRUE(orderContains(first, kApA));  // attempted this cycle (its one window, then suppressed).
    TEST_ASSERT_TRUE(orderContains(first, kApB));

    const auto suppressed = runCycle(engine, sniffer, now, present, onlyB);  // < 60 s later: still cooling.
    TEST_ASSERT_FALSE(orderContains(suppressed, kApA));  // suppressed by the cooldown.
    TEST_ASSERT_TRUE(orderContains(suppressed, kApB));

    now += kBaseCooldownMs + 1000;  // cross the base cooldown.
    const auto reeligible = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_TRUE(orderContains(reeligible, kApA));  // cooldown expired -> re-attempted.
}

void test_the_cooldown_doubles_with_each_consecutive_miss(void) {
    // Scenario E (the exponential half): after a first miss the base cooldown (60 s) re-eligibles kApA; a
    // second consecutive miss doubles it to 120 s, so crossing only another 60 s is NOT enough — kApA stays
    // suppressed until the full doubled span elapses. Fail-before (a fixed cooldown): a second 60 s jump
    // would re-attempt it.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> onlyB = {kApB};
    uint32_t now = 0;

    runCycle(engine, sniffer, now, present, onlyB);  // miss 1 -> cooldown 60 s.
    now += kBaseCooldownMs + 1000;                   // cross 60 s.
    const auto secondMiss = runCycle(engine, sniffer, now, present, onlyB);  // miss 2 -> cooldown 120 s.
    TEST_ASSERT_TRUE(orderContains(secondMiss, kApA));  // re-attempted after the first (60 s) cooldown.

    now += kBaseCooldownMs + 1000;  // only ~60 s: less than the doubled 120 s cooldown.
    const auto stillCooling = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_FALSE(orderContains(stillCooling, kApA));  // the doubling holds it suppressed.

    now += kBaseCooldownMs;  // the rest of the 120 s span.
    const auto afterDoubled = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_TRUE(orderContains(afterDoubled, kApA));  // re-attempted once the doubled cooldown elapses.
}

void test_a_capture_clears_the_cooldown_and_resets_the_escalation(void) {
    // Scenario F: kApA misses twice (cooldown escalates to 120 s), then on its re-attempt it captures — which
    // clears its memory (attempts 0, no cooldown). The next cycle attempts it immediately (no cooldown), and
    // a fresh miss uses the BASE 60 s again, not the escalated span. Fail-before: without the capture-clear
    // the escalation persists and a 60 s jump would not re-eligible it after the post-capture miss.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> onlyB = {kApB};
    const std::vector<const uint8_t*> bothProductive = {kApA, kApB};
    uint32_t now = 0;

    runCycle(engine, sniffer, now, present, onlyB);  // miss 1 -> 60 s.
    now += kBaseCooldownMs + 1000;
    runCycle(engine, sniffer, now, present, onlyB);  // miss 2 -> 120 s.
    now += 2 * kBaseCooldownMs + 1000;               // cross the 120 s.
    const auto capturedCycle = runCycle(engine, sniffer, now, present, bothProductive);  // kApA captures -> cleared.
    TEST_ASSERT_TRUE(orderContains(capturedCycle, kApA));

    const auto immediatelyAttempted = runCycle(engine, sniffer, now, present, onlyB);  // no time jump.
    TEST_ASSERT_TRUE(orderContains(immediatelyAttempted, kApA));  // cleared cooldown -> attempted at once (then misses).

    now += kBaseCooldownMs + 1000;  // one base span: enough only if the escalation reset to 60 s.
    const auto afterBaseAgain = runCycle(engine, sniffer, now, present, onlyB);
    TEST_ASSERT_TRUE(orderContains(afterBaseAgain, kApA));  // base cooldown again, so re-attempted (escalation reset).
}

void test_a_productive_hunt_is_never_backed_off(void) {
    // Both APs capture every cycle, so neither ever accrues a miss or a cooldown; both stay attempted across
    // many cycles. Proves the backoff is miss-driven, never an over-eager filter.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> both = {kApA, kApB};
    uint32_t now = 0;

    for (uint32_t c = 0; c < 8; ++c) {
        const auto order = runCycle(engine, sniffer, now, present, both);
        TEST_ASSERT_TRUE(orderContains(order, kApA));
        TEST_ASSERT_TRUE(orderContains(order, kApB));
    }
}

void test_all_suppressed_degrades_to_rediscovery_not_a_spin(void) {
    // Scenario G: once every discovered AP is in cooldown, selection finds no candidate and falls through to
    // a fresh discovery sweep — never a busy-loop, never a capture.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig());
    TEST_ASSERT_TRUE(engine.begin(0));

    const std::vector<CycleAp> present = {{kApA, 1}, {kApB, 6}};
    const std::vector<const uint8_t*> none = {};
    uint32_t now = 0;

    const auto firstCycle = runCycle(engine, sniffer, now, present, none);  // both miss -> both cooldown.
    TEST_ASSERT_EQUAL_UINT32(2, firstCycle.size());  // both attempted this cycle (their one window each).

    const auto afterAllCooling = runCycle(engine, sniffer, now, present, none);  // < 60 s later: both cooling.
    TEST_ASSERT_EQUAL_UINT32(0, afterAllCooling.size());  // nothing attempted.
    TEST_ASSERT_EQUAL_UINT32(0, observer.captured.size());
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Discovering), static_cast<int>(engine.phase()));
}

// --- Clientless-PMKID engine integration (slice-0112; ADR-0110) ------------------------------------

void test_pmkid_m1_ends_the_window_reports_once_and_advances(void) {
    // A clientless-PMKID M1 (beacon + an M1 carrying a PMKID KDE, no M2) is a terminal capture (ADR-0110
    // #1): the window ends, the handshake is reported once through the observer, and the engine advances —
    // via the same ReportThenAdvance resume a 4-way takes, which also clears the AP's backoff memory
    // (ADR-0130 #54), so the backoff-clear follows by construction. Fail-before: without the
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
    TEST_ASSERT_EQUAL_UINT32(0, engine.qosNullTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxOk());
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

// --- QoS-Null quiet-client stimulation (slice-0133; ADR-0132) --------------------------------------

// Drive an armed engine to capturing kApA, with an observed client (a data frame heard this sweep) so the
// QoS-Null stimulator has a MAC to spoof. Returns with phase == Capturing, no Capturing tick yet.
static void driveToCapturingWithClient(HuntEngine& engine, FakeRadioSniffer& sniffer) {
    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(buildBeacon(kApA, "Alpha", 1));
    sniffer.deliver(buildDataFrame(kApA, kClient, /*fromAp=*/false));  // a station exchanges data with kApA.
    engine.tick(30);  // discovery ends -> quiesce toward capture.
    engine.tick(35);  // settle elapsed -> capture kApA; the QoS-Null cadence is armed at t=35.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
}

void test_qosnull_armed_engine_stimulates_the_observed_client(void) {
    // Armed and with an observed client, one Capturing tick fires a burst of qosNullBurstFrames (4) QoS-Null
    // frames spoofing the client MAC, with the PWR_MGT bit alternating. Fail-before: no QoS-Null injector.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setQosNullArmed(true);

    driveToCapturingWithClient(engine, sniffer);
    engine.tick(36);  // first Capturing tick: QoS-Null cadence due -> one 4-frame burst.

    TEST_ASSERT_EQUAL_UINT32(4, engine.qosNullTxOk());  // qosNullBurstFrames frames, all accepted.
    TEST_ASSERT_EQUAL_UINT32(0, engine.qosNullTxFail());
    TEST_ASSERT_EQUAL_UINT32(4, tx.count());

    // Each frame is a client-to-AP QoS Null-Data: RA=BSSID, TA=the spoofed client, A3=BSSID.
    const std::vector<uint8_t>& f0 = tx.frames[0];
    TEST_ASSERT_EQUAL_UINT32(kQosNullFrameLen, f0.size());
    TEST_ASSERT_EQUAL_UINT8(0xC8, f0[0]);                     // FC0: QoS Null-Data.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &f0[4], 6);           // Addr1 (RA) = BSSID.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kClient, &f0[10], 6);       // Addr2 (TA) = spoofed observed client.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &f0[16], 6);          // Addr3 (DA) = BSSID.
    // PWR_MGT alternates 1 (buffer) then 0 (flush) across the burst, so an even burst ends flushing.
    TEST_ASSERT_EQUAL_UINT8(0x11, tx.frames[0][1]);  // ToDS | PWR_MGT.
    TEST_ASSERT_EQUAL_UINT8(0x01, tx.frames[1][1]);  // ToDS only.
    TEST_ASSERT_EQUAL_UINT8(0x11, tx.frames[2][1]);
    TEST_ASSERT_EQUAL_UINT8(0x01, tx.frames[3][1]);
}

void test_qosnull_is_a_no_op_on_a_clientless_target(void) {
    // Mechanism (3) needs a real associated client to impersonate (ADR-0132): a beacon-only target has no
    // observed client, so the QoS-Null injector emits nothing even though it is armed with a transmitter.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setQosNullArmed(true);

    driveToCapturing(engine, sniffer);  // beacon only, no client data frame.
    engine.tick(36);
    engine.tick(51);  // past another cadence boundary — still nothing.
    TEST_ASSERT_EQUAL_UINT32(0, engine.qosNullTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.qosNullTxFail());
    TEST_ASSERT_EQUAL_UINT32(0, tx.count());
}

void test_qosnull_still_fires_on_a_pmf_required_target_while_deauth_is_suppressed(void) {
    // QoS-Null is a data frame 802.11w does not protect (ADR-0132), so unlike deauth it is NOT suppressed on
    // a PMF-Required target: with both armed, the PMF-Required AP is QoS-Null'd (its value) but not deauthed.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setDeauthArmed(true);    // armed, but PMF-Required suppresses it,
    engine.setQosNullArmed(true);   // while the PMF-exempt QoS-Null still runs.

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(withRsnPmf(buildBeacon(kApA, "Modern", 1), RsnPmf::Required));
    sniffer.deliver(buildDataFrame(kApA, kClient, /*fromAp=*/false));  // an observed client on the PMF AP.
    engine.tick(30);
    engine.tick(35);  // capture kApA (PMF-Required).
    engine.tick(36);  // QoS-Null burst fires; deauth suppressed.
    TEST_ASSERT_GREATER_THAN_UINT32(0, engine.qosNullTxOk());  // stimulated despite PMF,
    TEST_ASSERT_EQUAL_UINT32(0, engine.deauthTxOk());          // but never deauthed.
}

void test_qosnull_rejected_frames_count_as_fail(void) {
    // A refused QoS-Null frame lands in qosNullTxFail, never silently vanishes or counts as success (§3).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    tx.nextResult = false;  // the radio refuses every frame.
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setQosNullArmed(true);

    driveToCapturingWithClient(engine, sniffer);
    engine.tick(36);  // one burst attempted -> all refused.
    TEST_ASSERT_EQUAL_UINT32(4, tx.count());
    TEST_ASSERT_EQUAL_UINT32(0, engine.qosNullTxOk());
    TEST_ASSERT_EQUAL_UINT32(4, engine.qosNullTxFail());
}

// --- 802.11v BTM steering (slice-0135; ADR-0134) ---------------------------------------------------

// Drive an armed engine to capturing kApA as a PMF-Required target (so the BTM injector's PMF gate is
// satisfied). Returns with phase == Capturing at t=35; the BTM one-shot is due at 35 + btmInitialDelayMs.
static void driveToCapturingPmfRequired(HuntEngine& engine, FakeRadioSniffer& sniffer) {
    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(withRsnPmf(buildBeacon(kApA, "Modern", 1), RsnPmf::Required));
    engine.tick(30);  // discovery ends -> quiesce toward capture.
    engine.tick(35);  // settle elapsed -> capture kApA (PMF-Required); BTM due at 35 + 2 = 37.
    TEST_ASSERT_EQUAL(static_cast<int>(HuntEngine::Phase::Capturing), static_cast<int>(engine.phase()));
}

void test_btm_fires_once_on_a_pmf_required_target_after_the_delay(void) {
    // On a PMF-Required target, an armed BTM injector sends exactly one broadcast BTM Request once the
    // initial delay has elapsed, and never a second for the lock (one-shot). Fail-before: no BTM injector.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setBtmArmed(true);

    driveToCapturingPmfRequired(engine, sniffer);
    engine.tick(36);  // before the initial delay (due at 37) -> no BTM yet.
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxOk());
    engine.tick(38);  // delay elapsed -> exactly one BTM Request.
    TEST_ASSERT_EQUAL_UINT32(1, engine.btmTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxFail());
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());

    // The frame is a broadcast WNM Action: FC0=0xD0, DA=broadcast, SA=A3=BSSID, candidate=LAA-flipped BSSID.
    const std::vector<uint8_t>& f = tx.frames[0];
    TEST_ASSERT_EQUAL_UINT32(kBtmFrameLen, f.size());
    TEST_ASSERT_EQUAL_UINT8(0xD0, f[0]);                     // management Action subtype.
    const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(broadcast, &f[4], 6);     // Addr1 (DA) = broadcast.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &f[10], 6);         // Addr2 (SA) = BSSID.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kApA, &f[16], 6);         // Addr3 = BSSID.
    TEST_ASSERT_EQUAL_UINT8(0x0A, f[24]);                   // WNM category.
    TEST_ASSERT_EQUAL_UINT8(0x07, f[25]);                   // BTM Request action.
    const uint8_t candidate[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};  // kApA[0] ^ 0x02.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(candidate, &f[33], 6);   // Neighbor Report candidate BSSID.
    TEST_ASSERT_EQUAL_UINT8(1, f[44]);                     // channel = the target's channel (parked ch 1).

    engine.tick(50);  // still within the capture window -> one-shot holds, no second frame.
    TEST_ASSERT_EQUAL_UINT32(1, engine.btmTxOk());
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());
}

void test_btm_is_a_no_op_on_a_non_pmf_required_target(void) {
    // BTM fires ONLY on a PMF-Required target (the inverse of deauth's suppression, ADR-0134): a PMF-Capable
    // (MFPC-only) AP does not require PMF, so deauth/solicit already work there and BTM adds nothing.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setBtmArmed(true);

    TEST_ASSERT_TRUE(engine.begin(0));
    sniffer.deliver(withRsnPmf(buildBeacon(kApA, "Capable", 1), RsnPmf::Capable));
    engine.tick(30);
    engine.tick(35);  // capture kApA (PMF-Capable, not required).
    engine.tick(38);  // past the BTM delay -> still nothing (not PMF-Required).
    engine.tick(50);
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxFail());
    TEST_ASSERT_EQUAL_UINT32(0, tx.count());
}

void test_btm_fires_on_a_clientless_pmf_required_target(void) {
    // BTM is broadcast and client-independent (ADR-0134), unlike QoS-Null which no-ops clientless: a
    // PMF-Required beacon-only target (no observed client) still gets one BTM Request. This is the clientless
    // nudge the sibling split into a second slice; here it falls out of the one broadcast injector.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setBtmArmed(true);

    driveToCapturingPmfRequired(engine, sniffer);  // beacon only, no client data frame.
    engine.tick(38);  // delay elapsed -> one BTM Request despite no observed client.
    TEST_ASSERT_EQUAL_UINT32(1, engine.btmTxOk());
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());
}

void test_btm_disarmed_sends_nothing_on_a_pmf_required_target(void) {
    // The arm gate specifically: a PMF-Required target where BTM WOULD fire if armed, but the arm is off, so
    // nothing is transmitted (a transmitter present alone arms nothing, the §4 #16 refinement, ADR-0134).
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);  // BTM arm NOT set.

    driveToCapturingPmfRequired(engine, sniffer);
    engine.tick(38);
    engine.tick(50);
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxOk());
    TEST_ASSERT_EQUAL_UINT32(0, tx.count());
}

void test_btm_rejected_frame_counts_as_fail(void) {
    // A refused BTM frame lands in btmTxFail, never silently vanishes or counts as success (§3). The one-shot
    // latch is set before TX, so a refusal does not re-loop the injection.
    FakeRadioSniffer sniffer;
    RecordingObserver observer;
    ApRegistry registry;
    FakeRawTransmitter tx;
    tx.nextResult = false;  // the radio refuses every frame.
    HuntEngine engine(sniffer, registry, observer, kHopChannels, 3, testConfig(), &tx);
    engine.setBtmArmed(true);

    driveToCapturingPmfRequired(engine, sniffer);
    engine.tick(38);  // one BTM attempted -> refused.
    engine.tick(50);  // one-shot: no retry despite the failure.
    TEST_ASSERT_EQUAL_UINT32(1, tx.count());
    TEST_ASSERT_EQUAL_UINT32(0, engine.btmTxOk());
    TEST_ASSERT_EQUAL_UINT32(1, engine.btmTxFail());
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
    RUN_TEST(test_an_inbound_m1_pauses_then_resumes_the_deauth_burst);
    RUN_TEST(test_an_inbound_m3_also_arms_the_deauth_pause);
    RUN_TEST(test_no_deauth_pause_carries_across_a_retarget);
    RUN_TEST(test_a_solicited_m1_does_not_pause_deauth);
    RUN_TEST(test_pmf_suppression_and_the_pause_coexist);
    RUN_TEST(test_snapshot_reflects_discovering);
    RUN_TEST(test_snapshot_reflects_populated_capturing);
    RUN_TEST(test_snapshot_hides_target_when_not_capturing);
    RUN_TEST(test_snapshot_rssi_bucket_reflects_the_target_discovery_signal);
    RUN_TEST(test_snapshot_reports_pmkid_on_a_clientless_m1);
    RUN_TEST(test_rssi_bucket_maps_dbm_to_coarse_levels);
    RUN_TEST(test_cracked_ap_is_never_targeted_but_uncracked_one_is);
    RUN_TEST(test_with_no_lookup_every_ap_is_targeted);
    RUN_TEST(test_all_cracked_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_snapshot_reports_targets_exhausted_when_all_filtered);
    RUN_TEST(test_normal_end_of_cycle_rediscovery_is_not_exhaustion);
    RUN_TEST(test_an_empty_sweep_clears_a_prior_exhaustion);
    RUN_TEST(test_open_ap_is_never_targeted_but_encrypted_one_is);
    RUN_TEST(test_all_open_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_hidden_ssid_ap_is_never_targeted_but_named_one_is);
    RUN_TEST(test_all_hidden_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_a_named_ap_with_a_malformed_first_beacon_is_still_targeted);
    RUN_TEST(test_submitted_ap_is_never_targeted_but_unsubmitted_one_is);
    RUN_TEST(test_submitted_lookup_wired_but_empty_targets_every_ap);
    RUN_TEST(test_all_submitted_degrades_to_rediscovery_not_a_spin);
    RUN_TEST(test_stronger_ap_is_attempted_before_a_weaker_one);
    RUN_TEST(test_a_lone_weak_ap_is_still_captured_deprioritise_never_skip);
    RUN_TEST(test_targets_are_rssi_ordered_strongest_first);
    RUN_TEST(test_client_observed_ap_is_attempted_before_a_beacon_only_ap_of_equal_signal);
    RUN_TEST(test_pmf_required_ap_is_deprioritised_only_when_deauth_is_the_sole_lever);
    RUN_TEST(test_an_empty_window_suppresses_the_ap_until_its_cooldown_expires);
    RUN_TEST(test_the_cooldown_doubles_with_each_consecutive_miss);
    RUN_TEST(test_a_capture_clears_the_cooldown_and_resets_the_escalation);
    RUN_TEST(test_a_productive_hunt_is_never_backed_off);
    RUN_TEST(test_all_suppressed_degrades_to_rediscovery_not_a_spin);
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
    RUN_TEST(test_qosnull_armed_engine_stimulates_the_observed_client);
    RUN_TEST(test_qosnull_is_a_no_op_on_a_clientless_target);
    RUN_TEST(test_qosnull_still_fires_on_a_pmf_required_target_while_deauth_is_suppressed);
    RUN_TEST(test_qosnull_rejected_frames_count_as_fail);
    RUN_TEST(test_btm_fires_once_on_a_pmf_required_target_after_the_delay);
    RUN_TEST(test_btm_is_a_no_op_on_a_non_pmf_required_target);
    RUN_TEST(test_btm_fires_on_a_clientless_pmf_required_target);
    RUN_TEST(test_btm_disarmed_sends_nothing_on_a_pmf_required_target);
    RUN_TEST(test_btm_rejected_frame_counts_as_fail);
    return UNITY_END();
}
