/**
 * @file test_autohunt_scoring.cpp
 * @brief Native unit tests for the pure composite target score (ADR-0130).
 *
 * Pins each weight of scoreTarget() so a later tuning cannot drift a constant without a red test (and a
 * superseding ADR). The ordering *consequences* at the engine (a client AP attempted before a beacon-only
 * one, a PMF AP deprioritised) live in test_hunt_engine; this suite owns the arithmetic alone.
 */
#include <unity.h>

#include "net/autohunt_scoring.h"

using namespace sapper;

// A neutral baseline: a plain encrypted AP, no clients, no PMF, no arms, no prior failures. Each test
// flips exactly the fields it exercises so the delta it asserts is unambiguous.
static TargetScoreInputs base(int8_t rssi) {
    TargetScoreInputs in{};
    in.rssi = rssi;
    in.clientsObserved = false;
    in.pmfRequired = false;
    in.deauthArmed = false;
    in.solicitArmed = false;
    in.qosNullArmed = false;
    in.btmSteerArmed = false;
    in.priorFailures = 0;
    return in;
}

void setUp(void) {}
void tearDown(void) {}

void test_base_score_is_rssi_plus_offset(void) {
    // The continuous ordering the ADR-0068 floor's two buckets discarded: a -40 dBm AP starts at 60, a
    // -90 dBm at 10, so a stronger AP always outscores a weaker one absent any other term.
    TEST_ASSERT_EQUAL_INT16(60, scoreTarget(base(-40)));
    TEST_ASSERT_EQUAL_INT16(10, scoreTarget(base(-90)));
    TEST_ASSERT_EQUAL_INT16(kRssiBaseOffset, scoreTarget(base(0)));
}

void test_unset_rssi_sorts_lowest_without_a_special_case(void) {
    // kRssiUnset (INT8_MIN, -128) lands at -28, below every real reading, so a never-populated entry sorts
    // last rather than being treated as strong.
    TEST_ASSERT_EQUAL_INT16(static_cast<int16_t>(INT8_MIN) + kRssiBaseOffset, scoreTarget(base(INT8_MIN)));
    TEST_ASSERT_TRUE(scoreTarget(base(INT8_MIN)) < scoreTarget(base(-90)));
}

void test_client_presence_boost_applies_only_with_deauth_armed(void) {
    // A client is what a deauth burst needs to force a reassociation, so the boost weights deauth
    // productivity: it applies only when clients were observed AND deauth is armed.
    TargetScoreInputs in = base(-50);
    in.clientsObserved = true;
    in.deauthArmed = true;
    TEST_ASSERT_EQUAL_INT16(50 + kClientPresenceBoost, scoreTarget(in));

    // Clients observed but deauth not armed: no boost (nothing to deauth for).
    TargetScoreInputs noArm = base(-50);
    noArm.clientsObserved = true;
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(noArm));

    // Deauth armed but no client observed: no boost (a boost is never a penalty; the zero-client AP just
    // scores on signal, so the clientless-solicit path is never starved — ADR-0128).
    TargetScoreInputs noClient = base(-50);
    noClient.deauthArmed = true;
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(noClient));
}

void test_client_boost_withheld_when_only_solicit_is_armed(void) {
    // Solicit is clientless (ADR-0110), so an observed client does not predict a solicit capture: a
    // solicit-only hunt scores every AP on signal alone and never prefers a client AP.
    TargetScoreInputs in = base(-50);
    in.clientsObserved = true;
    in.solicitArmed = true;  // deauth stays off.
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(in));
}

void test_pmf_demote_only_when_deauth_is_the_sole_lever(void) {
    // A PMF-Required AP drops an unprotected deauth (ADR-0126), so when deauth is the only armed lever it
    // is unproductive and demoted. Withheld the moment solicit is armed (the PMKID solicit is PMF-exempt).
    TargetScoreInputs deauthOnly = base(-50);
    deauthOnly.pmfRequired = true;
    deauthOnly.deauthArmed = true;
    TEST_ASSERT_EQUAL_INT16(50 - kPmfDeauthOnlyDemote, scoreTarget(deauthOnly));

    // Deauth AND solicit armed: no demote, the PMF AP is a full-value solicit target.
    TargetScoreInputs both = base(-50);
    both.pmfRequired = true;
    both.deauthArmed = true;
    both.solicitArmed = true;
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(both));

    // Passive (neither armed): no demote (nothing is being transmitted to be dropped).
    TargetScoreInputs passive = base(-50);
    passive.pmfRequired = true;
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(passive));

    // Solicit only: no demote (PMF-exempt path).
    TargetScoreInputs solicitOnly = base(-50);
    solicitOnly.pmfRequired = true;
    solicitOnly.solicitArmed = true;
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(solicitOnly));
}

void test_client_boost_applies_with_qosnull_armed_and_deauth_off(void) {
    // QoS-Null mechanism (3) impersonates an observed client (ADR-0132), so like deauth it profits from
    // one: the boost fires when QoS-Null is armed even with deauth off (the ADR-0130 #54(c) broadening).
    TargetScoreInputs in = base(-50);
    in.clientsObserved = true;
    in.qosNullArmed = true;  // deauth stays off.
    TEST_ASSERT_EQUAL_INT16(50 + kClientPresenceBoost, scoreTarget(in));

    // Still never a penalty: QoS-Null armed but no client observed scores on signal alone.
    TargetScoreInputs noClient = base(-50);
    noClient.qosNullArmed = true;
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(noClient));
}

void test_pmf_demote_withheld_when_qosnull_armed(void) {
    // A QoS-Null is a data frame 802.11w does not drop (ADR-0132), so a QoS-Null-armed hunt reaches a
    // PMF-Required AP: the deauth-only demote is withheld the moment QoS-Null is armed, exactly as for
    // solicit. Here deauth is also armed (so the demote would otherwise fire) to prove QoS-Null lifts it.
    TargetScoreInputs in = base(-50);
    in.pmfRequired = true;
    in.deauthArmed = true;
    in.qosNullArmed = true;  // solicit stays off.
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(in));
}

void test_pmf_demote_withheld_when_btm_armed(void) {
    // BTM steering is a PMF-Required-specific lever (ADR-0134): arming it is operator intent to pursue such
    // targets, so the deauth-only demote is withheld the moment BTM is armed. Here deauth is also armed (so
    // the demote would otherwise fire) and solicit/QoS-Null stay off, to prove BTM alone lifts it.
    TargetScoreInputs in = base(-50);
    in.pmfRequired = true;
    in.deauthArmed = true;
    in.btmSteerArmed = true;  // solicit and QoS-Null stay off.
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(in));

    // BTM does NOT weight the client-presence boost (it is broadcast/client-independent, unlike deauth and
    // QoS-Null): a client observed with only BTM armed scores on signal alone, no boost.
    TargetScoreInputs clientBtm = base(-50);
    clientBtm.clientsObserved = true;
    clientBtm.btmSteerArmed = true;  // deauth and QoS-Null stay off.
    TEST_ASSERT_EQUAL_INT16(50, scoreTarget(clientBtm));
}

void test_prior_failure_demote_accumulates_then_floors(void) {
    // Each consecutive empty window deprioritises the AP within the cycle, floored so a long streak cannot
    // drive it arbitrarily low (the engine cooldown, not the score, suppresses it outright).
    TargetScoreInputs in = base(-50);
    in.priorFailures = 1;
    TEST_ASSERT_EQUAL_INT16(50 - kPerFailureDemote, scoreTarget(in));
    in.priorFailures = 4;  // 4 * 5 == 20 == the floor exactly.
    TEST_ASSERT_EQUAL_INT16(50 - kMaxFailureDemote, scoreTarget(in));
    in.priorFailures = 10;  // well past the floor: clamped, never more than kMaxFailureDemote.
    TEST_ASSERT_EQUAL_INT16(50 - kMaxFailureDemote, scoreTarget(in));
}

void test_terms_combine_additively(void) {
    // A realistic mix: strong signal, a client, deauth armed, two prior failures, not PMF.
    TargetScoreInputs in = base(-45);  // base 55.
    in.clientsObserved = true;
    in.deauthArmed = true;             // +15.
    in.priorFailures = 2;              // -10.
    TEST_ASSERT_EQUAL_INT16(55 + kClientPresenceBoost - 2 * kPerFailureDemote, scoreTarget(in));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_base_score_is_rssi_plus_offset);
    RUN_TEST(test_unset_rssi_sorts_lowest_without_a_special_case);
    RUN_TEST(test_client_presence_boost_applies_only_with_deauth_armed);
    RUN_TEST(test_client_boost_withheld_when_only_solicit_is_armed);
    RUN_TEST(test_pmf_demote_only_when_deauth_is_the_sole_lever);
    RUN_TEST(test_client_boost_applies_with_qosnull_armed_and_deauth_off);
    RUN_TEST(test_pmf_demote_withheld_when_qosnull_armed);
    RUN_TEST(test_pmf_demote_withheld_when_btm_armed);
    RUN_TEST(test_prior_failure_demote_accumulates_then_floors);
    RUN_TEST(test_terms_combine_additively);
    return UNITY_END();
}
