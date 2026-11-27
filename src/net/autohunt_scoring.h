/**
 * @file autohunt_scoring.h
 * @brief Pure composite per-target score for hunt selection (ADR-0130), host-tested with no radio.
 *
 * Replaces ADR-0068's binary RSSI floor: instead of two partitions walked in discovery order, every
 * targetable AP gets a continuous signed score and selection picks the maximum. The score folds the
 * discovery RSSI (ADR-0068's retained seam datum), the observed-client signal (ADR-0128), the PMF tier
 * (ADR-0126), and the per-BSSID prior-failure count the engine keeps for the exponential backoff. It is
 * a free function with no state and no engine dependency, so the whole formula is unit-tested on the
 * native lane and each weight is pinned by a test (§4 #8 pure-core discipline). Selection ordering is
 * the consumer's (HuntEngine); this header owns only the arithmetic.
 */
#pragma once

#include <cstdint>

namespace sapper {

/// Inputs to the composite target score (ADR-0130). Every field is a value already in hand at selection
/// time: the discovery AP record (rssi, pmfRequired), the registry's current-sweep client count
/// (clientsObserved, ADR-0128), the two engine arm flags, and the backoff memory (priorFailures).
struct TargetScoreInputs {
    int8_t rssi;              ///< Discovery-time RSSI; kRssiUnset (INT8_MIN) sorts lowest without a special case.
    bool clientsObserved;     ///< >= 1 distinct station seen exchanging data with this AP this sweep (ADR-0128).
    bool pmfRequired;         ///< The RSN IE mandates Protected Management Frames (MFPR) (ADR-0126).
    bool deauthArmed;         ///< The deauth lever is armed this hunt (ADR-0029).
    bool solicitArmed;        ///< The clientless-PMKID solicit lever is armed this hunt (ADR-0110).
    bool qosNullArmed;        ///< The QoS-Null quiet-client stimulation lever is armed this hunt (ADR-0132).
    bool btmSteerArmed;       ///< The 802.11v BTM steering lever is armed this hunt (ADR-0134).
    uint8_t priorFailures;    ///< Consecutive empty capture windows for this BSSID (0 == fresh).
};

/// Offset that lifts the raw RSSI (roughly -100..-30 dBm) into a positive base: a -40 dBm AP starts at
/// 60, a -90 dBm at 10 (ADR-0130). Matches the sibling's normalisation (adversary:ADR-0161).
constexpr int16_t kRssiBaseOffset = 100;
/// Added when a client was observed AND a client-dependent lever (deauth OR QoS-Null) is armed: an
/// associated station is what a deauth burst needs to force a reassociation, and the station QoS-Null
/// mechanism (3) impersonates to flush buffered frames (ADR-0132), so the term weights the productivity
/// of either lever. A boost, never a penalty, and inert when neither is armed, so a zero-client AP is
/// never penalised and the clientless-solicit path is never starved (ADR-0128's binding constraint;
/// ADR-0130 #54 clause (c), broadened by ADR-0132).
constexpr int16_t kClientPresenceBoost = 15;
/// Subtracted when the AP is PMF-Required AND deauth is the only PMF-productive lever armed (deauth on,
/// solicit AND QoS-Null AND BTM off): an unprotected deauth is dropped by 802.11w, so such a target is
/// unproductive and should not win a round over an equal-signal non-PMF AP (ADR-0126/-0130). Withheld
/// when solicit or QoS-Null is armed, since both reach a PMF-Required AP (the PMKID solicit is PMF-exempt,
/// ADR-0110; a QoS-Null is a data frame 802.11w does not protect, ADR-0132); and withheld when BTM is
/// armed, a PMF-Required-specific lever whose arming is operator intent to pursue such targets (ADR-0134).
/// A demote, not a skip.
constexpr int16_t kPmfDeauthOnlyDemote = 20;
/// Subtracted per prior consecutive empty window, floored at kMaxFailureDemote: a repeatedly-empty AP is
/// deprioritised within the cycle without being suppressed (the engine's cooldown gate does the actual
/// suppression) (ADR-0130).
constexpr int16_t kPerFailureDemote = 5;
/// The floor on the cumulative prior-failure demote (ADR-0130): a four-times-empty AP is at most this
/// much worse than a fresh one of equal signal, never driven arbitrarily low by a long failure streak.
constexpr int16_t kMaxFailureDemote = 20;

/// The composite target score (ADR-0130): higher is a better capture bet. Selection picks the maximum
/// over the targetable candidates (open/cracked/submitted are hard-filtered upstream, not scored). Pure
/// and total: defined for every input, no allocation, no radio.
int16_t scoreTarget(const TargetScoreInputs& in) noexcept;

}  // namespace sapper
