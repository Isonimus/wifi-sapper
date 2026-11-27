/**
 * @file autohunt_scoring.cpp
 * @brief The composite per-target score arithmetic (ADR-0130). See autohunt_scoring.h for the contract.
 */
#include "net/autohunt_scoring.h"

namespace sapper {

int16_t scoreTarget(const TargetScoreInputs& in) noexcept {
    // Base: the continuous signal ordering the ADR-0068 floor's two buckets discarded.
    int16_t score = static_cast<int16_t>(in.rssi) + kRssiBaseOffset;

    // Client-presence boost: deauth productivity only (ADR-0128 constraint). Applied only when deauth is
    // armed, and only ever a boost, so a zero-client AP is never penalised and a solicit-only/passive
    // hunt scores every AP on signal alone, leaving the clientless-solicit path unstarved.
    if (in.clientsObserved && in.deauthArmed) {
        score += kClientPresenceBoost;
    }

    // PMF deauth-only demote: a PMF-Required AP is unproductive when deauth is the sole lever (802.11w
    // drops the unprotected burst, ADR-0126). Withheld when solicit is armed, since the PMKID solicit is
    // PMF-exempt and such an AP is then a full-value target. A demote, not a skip.
    if (in.pmfRequired && in.deauthArmed && !in.solicitArmed) {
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
