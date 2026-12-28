/**
 * @file hunt_engine.h
 * @brief The headless endless-AutoHunt state machine over the capture seams (ADR-0015).
 *
 * Orchestrates the existing pure pieces — a RadioSniffer (the only hardware seam), a ChannelHopper,
 * an ApRegistry, and a HandshakeCollector — into the loop the appliance is: Discovering (sweep the
 * band, enumerate APs) → Capturing (round-robin each discovered AP, collect its handshake) →
 * Discovering, forever. On a wpa-sec-valid handshake it raises a capture-ready event and moves on; it
 * never uploads, connects as a station, or drives a display (headless — ADR-0001; slice-5/7 subscribe
 * to the event).
 *
 * The engine is itself the sniffer's single, stable FrameConsumer for the whole run (ADR-0015
 * decision #1). onFrame runs in the Wi-Fi-driver task and does nothing but load one atomic pointer and
 * forward the frame to the sink the current phase uses (decision #2) — the consumer is never swapped
 * under the running radio (which stop()/begin() cannot do safely, ADR-0011; §4 invariant #11). Every
 * transition that clears a sink passes through a non-blocking quiesce settle — the router aimed away,
 * a bounded wait on the caller's clock — so no sink is reset while the driver task may still be
 * writing it (decision #4; discharges the two cross-task audit items ADR-0011 and ADR-0013 parked
 * here). All state-machine work happens in tick(now); the radio never reaches the logic, so the whole
 * loop is host-tested through an injected fake sniffer and a fake clock (ADR-0004 lane 1).
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "net/ap_registry.h"
#include "net/autohunt_scoring.h"  // scoreTarget / TargetScoreInputs, for composite target selection (ADR-0130).
#include "net/channel_hopper.h"
#include "net/deauth.h"  // ManagementSubtype, for the armed-deauth burst (ADR-0029).
#include "net/handshake_collector.h"
#include "net/pmkid_solicit.h"  // buildAuthRequest/buildAssocRequest, for the solicit injector (ADR-0110).
#include "net/qos_null.h"  // buildQosNullFrame, for the QoS-Null quiet-client stimulator (ADR-0132).
#include "net/btm.h"  // buildBtmRequestFrame, for the 802.11v BTM steering injector (ADR-0134).
#include "net/handshake_consumer.h"
#include "net/hunt_snapshot.h"  // HuntPhase (aliased as Phase), HuntSnapshot, HuntSnapshotSource (ADR-0033).
#include "net/radio_sniffer.h"
#include "net/raw_transmitter.h"

namespace sapper {

struct CrackedLookup;    // net/cracked_lookup.h — the read-only isCracked(bssid) seam (ADR-0059/-0061 gate B).
struct SubmittedLookup;  // net/submitted_lookup.h — the read-only isSubmitted(bssid) seam (ADR-0065 gate C).

/// Notified of each wpa-sec-valid handshake the engine captures. Implemented off the engine (the
/// uploader, slice-5; the alerter, slice-7; a display) — the headless event boundary (ADR-0001). The
/// engine calls it from tick() on the app task, never in the driver callback, so the subscriber may do
/// heavy work (ADR-0015 decision #6). The handshake reference is valid only for the call.
class CaptureReadyObserver {
public:
    virtual ~CaptureReadyObserver() = default;
    virtual void onCaptureReady(const CapturedHandshake& handshake) = 0;
};

/// Loop tuning. The defaults are architecture-derived; the settle floor is a hardware measurement
/// (ADR-0015 decision #4, LEDGER), and the dwell floor is ADR-0013 decision #5's.
struct HuntConfig {
    uint32_t dwellMs = 300;            ///< Per-channel dwell during discovery (ADR-0013 decision #5).
    uint32_t discoverWindowMs = 4000;  ///< How long one discovery sweep runs before selecting targets.
    uint32_t captureWindowMs = 8000;   ///< How long to sit on one target before advancing.
    uint32_t settleMs = 20;            ///< Quiesce settle before a sink is reset/re-targeted.
    /// Cadence of the broadcast deauth burst during Capturing when a transmitter is injected
    /// (ADR-0029). Deliberately coarse: a deauthed client re-associates on a seconds scale and the
    /// 4-way handshake we want only completes *after* it does, so this leaves a listen gap rather
    /// than deauthing continuously. Architecture-derived, not yet a measurement (LEDGER, like dwell).
    uint32_t deauthIntervalMs = 2000;
    /// Post-M1/M3 deauth listen window (ADR-0141): when an M1 or M3 for the target arrives, the armed
    /// deauth burst is suppressed for this long so the induced four-way can complete, rather than our own
    /// burst kicking the client in the M1->M2 gap and nullifying it. Composes with deauthIntervalMs (it
    /// defers a due burst, it does not alter the cadence). The sibling's measured as-built
    /// (adversary:ADR-0245): ample for a normal four-way, well under the default cadence. Tuning deferred
    /// (LEDGER), like dwell/settle/deauth-cadence.
    uint32_t postM1ListenMs = 1500;
    /// Cadence of the clientless-PMKID solicit burst during Capturing when the solicit arm is set and a
    /// transmitter is present (ADR-0110 #2). Each burst is the blind pair (open-auth, then the association
    /// request an inter-frame gap later). Carried from the sibling's measured as-built ~1500 ms
    /// (adversary:ADR-0138); architecture-derived against our capture window, tuning deferred (LEDGER).
    uint32_t solicitIntervalMs = 1500;
    /// Floor on the gap between the open-auth and the association request of one solicit burst (ADR-0110
    /// #2). Realised non-blocking: the auth goes out on the due tick and the assoc on a later tick once
    /// this has elapsed, so the real gap is this value plus at most one app-loop tick (the safe direction;
    /// the AP holds the open-auth state well beyond it). The sibling's proven 25 ms (adversary:ADR-0138).
    uint32_t solicitInterFrameMs = 25;
    /// Cadence between QoS-Null stimulation bursts during Capturing when the QoS-Null arm is set, a
    /// transmitter is present, and the target has an observed client (ADR-0132). Each burst is a short
    /// inline run of qosNullBurstFrames frames with alternating PWR_MGT. Coarse by design: frequent enough
    /// that the AP's keep-alive/anti-flood sees pressure, infrequent enough that the sniffer gets quiet
    /// gaps to decode in. Architecture-derived from the sibling (adversary:ADR-0159, one burst/second);
    /// tuning deferred (LEDGER), like dwell/solicit-cadence.
    uint32_t qosNullIntervalMs = 1000;
    /// Frames per QoS-Null burst (ADR-0132), emitted back-to-back inline on the due tick, PWR_MGT
    /// alternating 1 (buffer) then 0 (flush). Kept even so the burst leaves the AP in the flush state, and
    /// small so the inline cost is sub-millisecond (the loop must not block, ADR-0093 #41). The sibling's
    /// 10 ms inter-frame spacing is dropped as it would require blocking; tuning deferred (LEDGER).
    uint8_t qosNullBurstFrames = 10;
    /// Delay from a PMF-Required target's retarget before the one-shot BTM Request fires (ADR-0134): a
    /// head start so passive capture and the solicit path get the first stretch of the window before the
    /// BTM nudge, the Sapper analogue of the sibling's "first half" / "10 s" rule (adversary:slice-0155/
    /// 0156). Half the capture window by default. Architecture-derived; tuning deferred (LEDGER).
    uint32_t btmInitialDelayMs = 4000;
};

/// Exponential-backoff cooldown base (ADR-0130 #54): an AP's first empty capture window suppresses it in
/// target selection for this long before it is eligible again. Each further consecutive miss doubles the
/// cooldown (bounded by kCooldownShiftCap) up to kMaxCooldownMs. Supersedes ADR-0070's fixed
/// miss/cycle cadence: the cooldown grows with demonstrated unproductivity, so a genuinely dead AP spends
/// fewer windows while a briefly-idle one is retried sooner than the old three-miss cliff. Carried from
/// the sibling's measured as-built value (adversary:ADR-0161); architecture-derived against our window
/// cadence, tuning deferred (LEDGER), like dwell/settle/deauth-cadence.
constexpr uint32_t kBaseCooldownMs = 60UL * 1000;
/// Ceiling on the exponential cooldown (ADR-0130 #54): a demonstrably dead AP is still re-attempted at
/// least this often, so no targetable handshake is permanently forfeited (ADR-0070's retained
/// bounded-re-attempt principle, now time-based). 15 minutes.
constexpr uint32_t kMaxCooldownMs = 15UL * 60 * 1000;
/// Cap on the left-shift of the cooldown doubling (ADR-0130 #54): the schedule is
/// kBaseCooldownMs << min(misses - 1, this), i.e. 60s, 120s, 240s, 480s, 960s (clamped to the 900s
/// ceiling), then the ceiling. Pins the doubling count and keeps the shift from overflowing.
constexpr uint32_t kCooldownShiftCap = 4;
/// The most APs the per-target memory table tracks at once (ADR-0130 #54) — one discovery sweep's worth,
/// as ADR-0070's backoff table was. Beyond it the soonest-eligible entry is evicted; a mis-eviction only
/// drops a memory (the AP is re-attempted fresh), never a missed capture, so the bound fails toward
/// attempting.
constexpr size_t kMaxTargetMemoryEntries = kMaxDiscoveredAps;

/**
 * @brief Drives the endless discover→capture→discover loop over the capture seams.
 *
 * Construct with the seam, the sinks it owns/uses, an observer, and the hop channel list; call
 * begin(now) once, then tick(now) every app-loop iteration with a rising clock. The engine owns the
 * HandshakeCollector (re-targeted across the round-robin) and drives the caller-supplied ApRegistry
 * and RadioSniffer. The caller must not destroy the engine or its sinks within one settleMs of stop()
 * — the driver callback cannot be hard-joined (ADR-0011).
 */
class HuntEngine : public FrameConsumer, public HuntSnapshotSource {
public:
    /// The loop phase. Aliased to the shared HuntPhase (ADR-0033) so `HuntEngine::Phase::X` still names
    /// it while the pull-snapshot POD header can name the enum without including the engine.
    using Phase = HuntPhase;

    /// @param transmitter Optional raw-TX seam (ADR-0029). A non-null transmitter means only that the
    ///        raw-TX path is *available*; it no longer alone arms anything (ADR-0110 #5, the §4 #16
    ///        refinement). What is transmitted is gated by four independent default-off arms,
    ///        setDeauthArmed / setSolicitArmed / setQosNullArmed / setBtmArmed: deauth needs a transmitter
    ///        AND the deauth arm, solicit a transmitter AND the solicit arm, QoS-Null a transmitter AND the
    ///        QoS-Null arm AND an observed client on the target (ADR-0132), BTM a transmitter AND the BTM
    ///        arm AND a PMF-Required target (ADR-0134). `nullptr` (the default) is a purely passive hunt:
    ///        the disarmed state a shipped appliance holds until the operator arms it (invariant #16). The
    ///        engine still *builds* frames only through the pure `buildDeauthFrame`/`buildAuthRequest`/
    ///        `buildAssocRequest`/`buildQosNullFrame`/`buildBtmRequestFrame`.
    HuntEngine(RadioSniffer& sniffer, ApRegistry& registry, CaptureReadyObserver& observer,
               const uint8_t* channels, size_t channelCount, const HuntConfig& config = {},
               RawTransmitter* transmitter = nullptr);

    /// Arm gate B (ADR-0061, §4 #28): consult @p lookup in target selection and skip any discovered AP
    /// it reports already cracked — never tuning to, capturing, or (so, never) deauthing it. Off by
    /// default: an unset lookup (`nullptr`) is the purely-frame-fed engine of §4 #8/#10, targeting every
    /// discovered AP. The lookup is read only on the app task (target selection), never in onFrame, so
    /// it adds no persisted-state read to the frame path. Mirrors UploadSupervisor::setCrackedLookup
    /// (gate A) and the optional RawTransmitter arm.
    void setCrackedLookup(const CrackedLookup& lookup) { crackedLookup_ = &lookup; }

    /// Arm gate C (ADR-0065, §4 #30): consult @p lookup in target selection and skip any discovered AP
    /// it reports already submitted to wpa-sec — the general form of gate B (submitted ⊇ cracked), so it
    /// skips a network from the moment a valid handshake landed, not merely once it is cracked. Off by
    /// default: an unset lookup (`nullptr`) leaves the engine unchanged. Read only on the app task
    /// (target selection), never in onFrame, so §4 #8/#10 hold as with gate B. Complements — does not
    /// replace — setCrackedLookup: a target is skipped if cracked OR submitted, keeping the cracked
    /// floor authoritative even after a local submitted-set loss (ADR-0065 #4).
    void setSubmittedLookup(const SubmittedLookup& lookup) { submittedLookup_ = &lookup; }

    /// Arm deauth (ADR-0029, §4 #16): during Capturing, broadcast deauth/disassoc at the current target
    /// to force reassociation. Off by default; takes effect only when a transmitter was also injected.
    /// Decoupled from the transmitter's presence by ADR-0110 #5 (the §4 #16 refinement) so a device can
    /// be solicit-armed with deauth off. App task only; the engine still builds frames only through the
    /// pure `buildDeauthFrame`.
    void setDeauthArmed(bool armed) { deauthArmed_ = armed; }

    /// Arm clientless-PMKID solicitation (ADR-0110 #2/#5): during Capturing, inject the blind pair
    /// (open-auth, then an association request with a CCMP+PSK RSN IE) on the solicit cadence to draw an
    /// M1 with a PMKID KDE from a PMK-caching AP with no client present. Off by default; takes effect only
    /// when a transmitter was also injected. Independent of the deauth arm — the four combinations give
    /// the sibling's passive / Deauth / PMKID / Both strategy (ADR-0110 #5). App task only; frames are
    /// built only through the pure `buildAuthRequest`/`buildAssocRequest`.
    void setSolicitArmed(bool armed) { solicitArmed_ = armed; }

    /// Arm QoS-Null quiet-client stimulation (ADR-0132): during Capturing, emit QoS Null-Data bursts
    /// spoofing an observed client's MAC with an alternating PWR_MGT bit, to flush buffered frames (a
    /// queued GTK rekey) or trip an anti-flood teardown into a real four-way. Off by default; takes effect
    /// only when a transmitter was injected AND the target has an observed client (ADR-0128). The third
    /// independent arm beside deauth and solicit (§4 #16 refined to three flags); unlike deauth it is NOT
    /// suppressed under PMF-Required, since a QoS-Null is a data frame 802.11w does not protect (its
    /// value). App task only; frames are built only through the pure `buildQosNullFrame`.
    void setQosNullArmed(bool armed) { qosNullArmed_ = armed; }

    /// Arm 802.11v BTM steering (ADR-0134): during Capturing against a PMF-Required target, inject one
    /// broadcast BSS Transition Management Request naming a bogus candidate BSSID, so a client that honours
    /// unprotected BTM against the spec roams off and reassociates to the real AP, issuing a four-way. Off
    /// by default; takes effect only when a transmitter was injected AND the target is PMF-Required (the
    /// inverse of deauth's suppression: on a non-PMF AP deauth/solicit already work, ADR-0126). The fourth
    /// independent arm (§4 #16 refined to four flags); broadcast, so client-independent (unlike QoS-Null).
    /// One frame per target lock, never a burst. Experimental: whether the frame survives PMF is unproven
    /// (adversary:ADR-0153), the on-air question carried in the LEDGER. App task only; the frame is built
    /// only through the pure `buildBtmRequestFrame`.
    void setBtmArmed(bool armed) { btmArmed_ = armed; }

    /// Install the engine as the sniffer's consumer on the first hop channel and enter Discovering.
    /// Returns false (and stays Idle) if the sniffer could not enter promiscuous mode.
    bool begin(uint32_t nowMs);

    /// Advance the state machine. Idempotent when Idle.
    void tick(uint32_t nowMs);

    /// Aim the router away and leave promiscuous mode. The caller stops ticking after this.
    void stop();

    /// Driver-task context: forward one raw frame (and its @p rssi) to the active sink, nothing else
    /// (ADR-0015 #2). RSSI is receiver metadata passed straight through; the engine parses no protocol.
    void onFrame(const uint8_t* frame, uint16_t len, int8_t rssi) override;

    // --- Observation (app task), for the probe and the host tests. ---
    Phase phase() const { return phase_; }
    uint8_t parkedChannel() const { return parkedChannel_; }
    size_t discoveredCount() const { return registry_.count(); }
    /// The BSSID being captured, or nullptr when not in Capturing.
    const uint8_t* capturingBssid() const;
    /// Monotonic counts of deauth/disassoc frames the raw-TX seam accepted / rejected (ADR-0029), for
    /// a surface and the on-air verify. Both stay 0 on a disarmed (nullptr-transmitter) engine.
    uint32_t deauthTxOk() const { return deauthTxOk_; }
    uint32_t deauthTxFail() const { return deauthTxFail_; }
    /// Monotonic counts of solicit auth/assoc frames the raw-TX seam accepted / rejected (ADR-0110), for a
    /// surface and the on-air verify. Both stay 0 unless the solicit arm is set and a transmitter present.
    uint32_t solicitTxOk() const { return solicitTxOk_; }
    uint32_t solicitTxFail() const { return solicitTxFail_; }
    /// Monotonic counts of QoS-Null stimulation frames the raw-TX seam accepted / rejected (ADR-0132), for a
    /// surface and the on-air verify. Both stay 0 unless the QoS-Null arm is set, a transmitter is present,
    /// and the target has an observed client.
    uint32_t qosNullTxOk() const { return qosNullTxOk_; }
    uint32_t qosNullTxFail() const { return qosNullTxFail_; }
    /// Monotonic counts of BTM Request frames the raw-TX seam accepted / rejected (ADR-0134), for a surface
    /// and the on-air verify. Both stay 0 unless the BTM arm is set, a transmitter is present, and a
    /// PMF-Required target was captured (one BTM is sent per such lock).
    uint32_t btmTxOk() const { return btmTxOk_; }
    uint32_t btmTxFail() const { return btmTxFail_; }

    /// The live pull snapshot the HUD reads (ADR-0033, §4 #18): current phase, parked channel, discovered
    /// count, and the in-flight target's identity + which of Beacon/M1–M4 the collector holds. A
    /// best-effort, lock-free, app-task read of driver-task-written state — cosmetic by design (see the
    /// impl comment); never a bus event.
    HuntSnapshot huntSnapshot() const override;

private:
    /// Post-settle action a Quiescing phase completes into.
    enum class Resume { Discovering, CaptureFromIndex, ReportThenAdvance, AdvanceNoReport };

    void enterQuiesce(uint32_t nowMs, Resume resume);
    void doEnterDiscovering(uint32_t nowMs);
    /// Select and start capturing the maximum-scoring eligible target this cycle (ADR-0130 #54), skipping
    /// any whose channel the radio rejects; falls back to discovery if none remain (ADR-0015 decision #5).
    void doStartCapturing(uint32_t nowMs);
    void advanceTarget(uint32_t nowMs);
    /// Retune the radio to @p channel and, only on success, record it as the parked channel and the
    /// registry's fallback (ADR-0013 decision #3). Returns whether the radio accepted the channel.
    bool retuneTo(uint8_t channel);
    /// While Capturing and armed, transmit one broadcast deauth+disassoc burst at the current target
    /// once the cadence is due (ADR-0029 #1). A no-op when the transmitter is null (disarmed). Suppressed
    /// during the post-M1/M3 listen window (ADR-0141, §4 #58): an inbound M1/M3 for the target (detected
    /// via the collector's clockless inFlightMsgSeq() edge) arms a pause so our own burst cannot sever the
    /// four-way it induced. The pause composes with the cadence, it does not alter deauthDueMs_.
    void maybeTransmitDeauth(uint32_t nowMs);
    /// Build (pure) and transmit one broadcast frame of @p subtype at @p bssid; tally the outcome.
    void transmitDeauthFrame(ManagementSubtype subtype, const uint8_t bssid[6]);
    /// While Capturing and solicit-armed, drive the non-blocking two-phase solicit burst (ADR-0110 #2):
    /// on a due cadence transmit the open-auth and arm the assoc for an inter-frame gap later; on a later
    /// tick once that gap has elapsed transmit the association request and arm the next cadence. A no-op
    /// when the transmitter is null or the solicit arm is off. App task only (reached from tick()).
    void maybeTransmitSolicit(uint32_t nowMs);
    /// Build (pure) and transmit one solicit frame from @p frame of @p len bytes (0 = build failed, e.g.
    /// buffer too small); tally the outcome into the solicit counters. A build failure counts as a fail.
    void transmitSolicitFrame(const uint8_t* frame, uint16_t len);
    /// While Capturing, QoS-Null-armed, with a transmitter and an observed client for the target, emit one
    /// QoS-Null stimulation burst once the cadence is due (ADR-0132): qosNullBurstFrames frames back-to-back
    /// inline with alternating PWR_MGT, then re-arm the cadence. Non-blocking (the inline burst is a
    /// sub-millisecond run of TX calls, ADR-0093 #41). NOT suppressed under PMF-Required (the frame is a
    /// data frame 802.11w does not protect). A no-op when disarmed, transmitter-less, or the target is
    /// clientless. App task only (reached from tick()).
    void maybeTransmitQosNull(uint32_t nowMs);
    /// Build (pure) and transmit one QoS-Null frame at the current target spoofing the captured client MAC,
    /// with @p pwrMgt and the running sequence number; tally the outcome into the QoS-Null counters. A build
    /// failure counts as a fail (§3).
    void transmitQosNullFrame(bool pwrMgt);
    /// While Capturing against a PMF-Required target, BTM-armed, with a transmitter, inject exactly one
    /// broadcast BTM Request once the initial delay has elapsed (ADR-0134): a client that honours it roams
    /// off and reassociates to the real AP. Fires ONLY on a PMF-Required target (the inverse of deauth's
    /// suppression) and is NOT gated on an observed client (broadcast, so client-independent). One-shot per
    /// target lock (the latch is cleared at retarget), never a burst. A no-op when disarmed,
    /// transmitter-less, the target is not PMF-Required, the delay has not elapsed, or it already fired this
    /// lock. App task only (reached from tick()).
    void maybeTransmitBtm(uint32_t nowMs);
    /// Build (pure) and transmit one BTM Request at the current target, candidate = the target BSSID with
    /// its locally-administered bit flipped; tally the outcome into the BTM counters. A build failure counts
    /// as a fail (§3).
    void transmitBtmFrame();

    /// Record how the capture window that just ended for @p bssid resolved, for the exponential backoff
    /// (ADR-0130 #54): @p captured true (a four-way OR a PMKID terminal) clears the AP's memory
    /// (rehabilitated: attempts 0, no cooldown), false increments its consecutive-miss count and sets a
    /// cooldown of kBaseCooldownMs doubled per miss up to kMaxCooldownMs from @p nowMs. App task only (the
    /// Quiescing-resume handler), never onFrame — §4 #8/#10 hold.
    void registerCaptureOutcome(const uint8_t* bssid, bool captured, uint32_t nowMs);
    /// Whether @p bssid is currently in cooldown at @p nowMs (its nextEligibleMs is still ahead), so
    /// target selection hard-skips it regardless of score (ADR-0130 #54). Wrap-safe. App task only.
    bool cooldownActive(const uint8_t* bssid, uint32_t nowMs) const;
    /// How many consecutive empty windows @p bssid has accrued (its prior-failure score term, ADR-0130
    /// #54), or 0 if not tracked. App task only.
    uint8_t priorFailures(const uint8_t* bssid) const;
    /// Index of @p bssid in the packed per-target memory table, or -1 if not tracked (ADR-0130 #54).
    int indexOfMemory(const uint8_t* bssid) const;
    /// Whether @p ap is a capturable target at @p nowMs: it passes the hard pre-filters (not open
    /// ADR-0063, not cracked gate B ADR-0061, not submitted gate C ADR-0065) and is not in cooldown
    /// (ADR-0130). Deliberately excludes the per-sweep attemptedThisCycle_ fairness mark — that is cycle
    /// ordering, not eligibility. The single predicate both target selection and the exhaustion count read,
    /// so they cannot drift (slice-0145). App task only (the cooldown read needs nowMs).
    bool isSelectable(const DiscoveredAp& ap, uint32_t nowMs) const;
    /// Insert @p bssid into the memory table (attempts 0, no cooldown), evicting the soonest-eligible
    /// entry if it is full; returns its index (ADR-0130 #54). Eviction fails toward attempting — see
    /// kMaxTargetMemoryEntries.
    int insertMemory(const uint8_t* bssid);

    RadioSniffer& sniffer_;
    ApRegistry& registry_;
    CaptureReadyObserver& observer_;
    RawTransmitter* transmitter_;  // null = no raw-TX path; the default (invariant #16, ADR-0110 #5).
    bool deauthArmed_ = false;     // deauth transmits only with a transmitter AND this (ADR-0110 #5).
    bool solicitArmed_ = false;    // solicit transmits only with a transmitter AND this (ADR-0110 #5).
    bool qosNullArmed_ = false;    // QoS-Null transmits only with a transmitter, this, AND a client (ADR-0132).
    bool btmArmed_ = false;        // BTM transmits only with a transmitter, this, AND a PMF-Required target (ADR-0134).
    const CrackedLookup* crackedLookup_ = nullptr;  // null = target every AP (gate B off; ADR-0061 #28).
    const SubmittedLookup* submittedLookup_ = nullptr;  // null = ignore submitted state (gate C off; ADR-0065 #30).
    HandshakeCollector collector_;         // owned; re-targeted across the round-robin.
    HandshakeConsumer handshakeConsumer_;  // wraps collector_ — must follow it in declaration order.
    ChannelHopper hopper_;
    HuntConfig config_;

    std::atomic<FrameConsumer*> activeSink_{nullptr};  // the one field onFrame and tick share.
    Phase phase_ = Phase::Idle;
    Resume resume_ = Resume::Discovering;
    uint32_t phaseDeadlineMs_ = 0;  // Discovering/Capturing window end.
    uint32_t quiesceUntilMs_ = 0;   // Quiescing settle end.
    size_t targetCount_ = 0;        // snapshot of registry.count() at discovery's end; the frozen capture pool.
    uint8_t parkedChannel_ = 0;     // the channel the radio last accepted.
    uint32_t deauthDueMs_ = 0;      // next-burst deadline while Capturing (armed); wrap-safe via reached().
    uint32_t pauseDeauthUntil_ = 0; // deauth suppressed until here after an inbound M1/M3 (ADR-0141); wrap-safe.
    uint32_t lastInFlightMsgSeq_ = 0;  // last collector inFlightMsgSeq() seen; an edge arms the pause (ADR-0141).
    uint32_t deauthTxOk_ = 0;       // deauth/disassoc frames the seam accepted.
    uint32_t deauthTxFail_ = 0;     // deauth/disassoc frames the seam rejected.
    char capturingSsid_[33] = {0};  // the current target's SSID, copied at retarget for the solicit assoc.
    int8_t capturingRssi_ = kRssiUnset;  // the target's discovery RSSI, copied at retarget for the HUD bucket (ADR-0116 #5).
    bool capturingPmfRequired_ = false;  // the target mandates PMF (copied at retarget): deauth is suppressed (ADR-0126).
    uint32_t solicitDueMs_ = 0;        // next solicit-burst (auth) deadline while Capturing; wrap-safe.
    uint32_t solicitAssocDueMs_ = 0;   // when the assoc of the in-flight burst may go out (auth time + gap).
    bool solicitAssocPending_ = false; // true between a sent auth and its assoc (the two-phase gap).
    uint32_t solicitTxOk_ = 0;         // solicit auth/assoc frames the seam accepted.
    uint32_t solicitTxFail_ = 0;       // solicit auth/assoc frames the seam rejected (incl. build failures).
    uint8_t capturingClientMac_[6] = {0};  // an observed client of the current target, copied at retarget to spoof (ADR-0132).
    bool capturingHasClient_ = false;  // whether the current target had an observed client (else QoS-Null no-ops).
    uint32_t qosNullDueMs_ = 0;        // next QoS-Null burst deadline while Capturing; wrap-safe via reached().
    uint16_t qosNullSeq_ = 0;          // running 802.11 sequence number across the QoS-Null stream.
    uint32_t qosNullTxOk_ = 0;         // QoS-Null frames the seam accepted.
    uint32_t qosNullTxFail_ = 0;       // QoS-Null frames the seam rejected (incl. build failures).
    uint32_t btmDueMs_ = 0;            // when the one-shot BTM may fire (retarget + btmInitialDelayMs); wrap-safe.
    bool btmInjectedThisTarget_ = false;  // one BTM per target lock; set after firing, cleared at retarget.
    uint8_t btmDialogToken_ = 1;       // nonzero running BTM Request dialog token.
    uint32_t btmTxOk_ = 0;             // BTM Request frames the seam accepted.
    uint32_t btmTxFail_ = 0;           // BTM Request frames the seam rejected (incl. build failures).

    /// One tracked AP's score-and-backoff memory (ADR-0130 #54), the evolution of ADR-0070's backoff
    /// entry: the consecutive-miss count feeds both the exponential cooldown and the prior-failure score
    /// term. A packed array scanned linearly (<= kMaxDiscoveredAps entries, app-task only), so no index
    /// structure earns its keep at this size (KISS). In-memory only: no persisted per-BSSID state (ADR-0130).
    struct TargetMemory {
        uint8_t bssid[6] = {0};
        uint8_t attempts = 0;          // consecutive empty capture windows; reset to 0 by a capture.
        uint32_t nextEligibleMs = 0;   // selection skips while nowMs is before this; 0 = eligible now.
    };
    TargetMemory memory_[kMaxTargetMemoryEntries];
    size_t memoryCount_ = 0;  // occupied entries, packed in [0, memoryCount_).

    /// Whether the last completed selection found zero eligible targets — the frozen pool is non-empty but
    /// every AP is hard-filtered or cooled (slice-0145). Set at the doStartCapturing fall-through (only when
    /// no AP is selectable at all, not when eligible APs merely remain unattempted), cleared on a successful
    /// selection. Read cosmetically by huntSnapshot() on the app task; a HUD debounce turns it into the
    /// "no targets" warning. In-memory, no persistence.
    bool targetsExhausted_ = false;

    /// Per-sweep "already attempted this enumeration cycle" marks, indexed by registry position (ADR-0130
    /// #54). The registry is frozen for a capture cycle (append-only, snapshotted at targetCount_), so the
    /// index is stable; reset at each discovery snapshot. Load-bearing: it is the max-score analogue of the
    /// superseded discovery-order cursor, stopping a just-captured strong AP (memory cleared, no cooldown)
    /// from being re-selected as the maximum in a tight loop before the manifest gate catches up.
    bool attemptedThisCycle_[kMaxDiscoveredAps] = {false};
};

}  // namespace sapper
