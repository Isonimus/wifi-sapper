/**
 * @file autohunt_scoring.cpp
 * @brief The composite per-target score arithmetic (ADR-0130). See autohunt_scoring.h for the contract.
 */
#include "net/autohunt_scoring.h"

namespace sapper {

int16_t scoreTarget(const TargetScoreInputs& in) noexcept {
    // Base: the continuous signal ordering the ADR-0068 floor's two buckets discarded.
    int16_t score = static_cast<int16_t>(in.rssi) + kRssiBaseOffset;

    // Client-presence boost: client-dependent-lever productivity (ADR-0128 constraint, broadened by
    // ADR-0132). Applied when a client was observed AND deauth OR QoS-Null is armed (both profit from an
    // associated station), and only ever a boost, so a zero-client AP is never penalised and a
    // solicit-only/passive hunt scores every AP on signal alone, leaving the clientless-solicit path
    // unstarved.
    if (in.clientsObserved && (in.deauthArmed || in.qosNullArmed)) {
        score += kClientPresenceBoost;
    }

    // PMF deauth-only demote: a PMF-Required AP is unproductive when deauth is the sole PMF-productive
    // lever (802.11w drops the unprotected burst, ADR-0126). Withheld when solicit or QoS-Null is armed,
    // since both reach a PMF-Required AP (solicit is PMF-exempt, ADR-0110; QoS-Null is an unprotected data
    // frame, ADR-0132); and withheld when BTM is armed, a PMF-Required-specific lever whose arming is
    // operator intent to pursue such targets (ADR-0134). Each makes such an AP a full-value target. A
    // demote, not a skip.
    if (in.pmfRequired && in.deauthArmed && !in.solicitArmed && !in.qosNullArmed && !in.btmSteerArmed) {
        score -= kPmfDeauthOnlyDemote;
    }

    // Prior-failure demote: deprioritise a repeatedly-empty AP within the cycle, floored so a long streak
    // cannot drive it arbitrarily low (the cooldown gate, not the score, suppresses it outright).
    int16_t failureDemote = static_cast<int16_t>(in.priorFailures) * kPerFailureDemote;
    if (failureDemote > kMaxFailureDemote) failureDemote = kMaxFailureDemote;
    score -= failureDemote;

    return score;
}

}  // namespace sapper
