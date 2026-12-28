/**
 * @file upload_supervisor.h
 * @brief The batched-drain arbiter above the HuntEngine and the uploader (ADR-0017 decision #5).
 *
 * The component that closes the capture→upload gap ADR-0015 decision #8 left open. It subscribes to
 * the HuntEngine's capture-ready event as a CaptureReadyObserver and does nothing there but enqueue
 * the handshake through the CaptureQueue — cheap, no radio change, the hunt keeps running. Only when
 * enough has accumulated (a pending-count ceiling) or enough time has passed (a time ceiling) does
 * tick() perform one batched drain cycle: stop the engine, wait the quiesce settle (ADR-0015
 * decision #4) so no promiscuous callback is in flight, bring the station up, upload the whole queue
 * over TLS, tear the station down, and resume hunting. Batching amortizes the multi-second STA
 * associate over the whole queue instead of thrashing the radio once per capture (decision #5).
 *
 * Everything here is pure and clock-driven: the engine, queue, uploader, and station control are all
 * injected seams, and time enters only through tick(now), so the whole arbitration — enqueue,
 * threshold, settle, drain, and the bounded-exponential backoff on failure (decision #7) — is
 * host-tested against fakes and a fake clock (ADR-0004 lane 1; slice-0018 Scenarios A-F). The radio,
 * TLS, and wpa-sec bytes are proved only by the on-air verify (Scenario G).
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "net/capture_queue.h"
#include "net/hc22000.h"  // kHc22000LineMax: sizes the drain-scratch hashline buffer (ADR-0109).
#include "net/hunt_engine.h"
#include "net/station_control.h"
#include "net/uploader.h"

namespace sapper {

class SyncSession;  // net/sync_session.h — held only as a pointer, so the heavy sync stack it pulls in
                    // (fetcher, manifest, parser) stays out of every translation unit that only uploads.
class EventBus;     // core/event_bus.h — held as a pointer; the supervisor publishes DrainStarted/
                    // DrainCompleted facts for surfaces (ADR-0021), no include needed in this header.
class WindowNotifier;  // net/window_notifier.h — an optional window-sharer flushed inside each STA
                       // window (the push webhook transmits there); held by pointer, wired post-ctor.
struct CrackedLookup;  // net/cracked_lookup.h — an optional read-only "is this BSSID cracked?" seam
                       // (ADR-0059 gate A); held by pointer, wired post-ctor. Pure abstract, no include.
struct SubmittedRecorder;  // net/submitted_lookup.h — an optional read+record "submitted to wpa-sec?" seam
                           // (ADR-0065 gate C); held by pointer, wired post-ctor. Pure abstract, no include.
class Hc22000Uploader;  // net/hc22000_uploader.h, the optional pwncrack upload seam (ADR-0109), sibling of
                        // Uploader; held by pointer, wired post-ctor with its key and its own submitted set.

/// Forwards the engine's capture-ready event to a target set after construction. It exists to break
/// a construction cycle: the HuntEngine takes its CaptureReadyObserver at construction, but the
/// UploadSupervisor takes the engine at construction, so neither can be built first. The relay is
/// built first, handed to the engine, then aimed at the supervisor — one indirection, no cycle. An
/// event arriving before the target is set is dropped (there is no supervisor to enqueue it yet).
class CaptureReadyRelay : public CaptureReadyObserver {
public:
    void setTarget(CaptureReadyObserver& target) { target_ = &target; }
    void onCaptureReady(const CapturedHandshake& handshake) override {
        if (target_ != nullptr) target_->onCaptureReady(handshake);
    }

private:
    CaptureReadyObserver* target_ = nullptr;
};

/// Drain arbitration tuning. Defaults are architecture-derived; settleMs must track the engine's own
/// HuntConfig.settleMs (ADR-0015 decision #4) since it guards the same in-flight-callback hazard.
struct UploadSupervisorConfig {
    size_t drainThreshold = 8;             ///< Pending captures that trigger a drain on their own.
    uint32_t maxDrainIntervalMs = 300000;  ///< Drain at least this often while anything is pending.
    uint32_t settleMs = 20;                ///< Quiesce settle after stop() before the STA mode change.
    uint32_t backoffBaseMs = 30000;        ///< Delay before the first retry after a failed cycle.
    uint32_t backoffCapMs = 900000;        ///< Ceiling the backoff grows to; must be >= backoffBaseMs,
                                           ///< or the first delay exceeds the "cap" before it clamps.
    uint32_t syncRetryIntervalMs = 60000;  ///< Min gap between sync-only STA windows (ADR-0019 decision
                                           ///< #6). A due sync opens its own window on this cadence — not
                                           ///< every tick (no radio spin) and NOT coupled to
                                           ///< maxDrainIntervalMs, so raising the upload ceiling cannot
                                           ///< starve the hourly sync. A *successful* sync stops being due
                                           ///< (SyncSession), so this only paces retries of a failing one.
};

/// The observable result of the most recent drain cycle. The supervisor uploads but does not sync or
/// alert (ADR-0017 decision #6); this getter is how the device surface reports a cycle and how the
/// on-air verify reads it, and it is the seam slice-6/7 will turn into a real event subscription.
struct DrainOutcome {
    bool ran = false;          ///< A cycle executed (as opposed to none yet).
    bool associated = false;   ///< The station came up TLS-ready.
    size_t accepted = 0;       ///< Uploads wpa-sec took fresh.
    size_t duplicate = 0;      ///< Uploads wpa-sec already held (also terminal success).
    size_t rejected = 0;       ///< Uploads kept for retry (non-success or unrecognised — decision #2).
    size_t purged = 0;         ///< Unreadable (corrupt) captures dropped so the queue can go clean (#1).
    size_t purgedUnuploadable = 0; ///< Captures that re-validate as uploadable to NO backend (a hidden SSID,
                                   ///< ADR-0146, or a handshake no longer isWpaSecValid/isPmkidValid) dropped at
                                   ///< drain instead of re-uploaded forever (ADR-0147, §4 #61). Resolved like a
                                   ///< purge, not an upload error.
    size_t skippedCracked = 0; ///< Already-recovered captures dropped without upload (ADR-0059 gate A) —
                               ///< resolved like a purge, so it is not counted as an upload error.
    size_t skippedSubmitted = 0; ///< Captures dropped without upload because every provisioned backend
                                 ///< already holds them (ADR-0065 gate C, generalised to both backends by
                                 ///< ADR-0109 #3), resolved like a purge, not counted as an upload error.
    size_t pwncrackAccepted = 0; ///< pwncrack uploads taken (ADR-0109). pwncrack never answers Duplicate.
    size_t pwncrackRejected = 0; ///< pwncrack uploads kept for retry (non-success/unrecognised).
    size_t pwncrackUnderivable = 0; ///< Captures with no hc22000 line for pwncrack (e.g. hidden SSID): pwncrack
                                    ///< is terminal for them (never blocks removal; wpa-sec still has the pcap).
    size_t storeErrors = 0;    ///< Removes that could not complete — a purge or post-upload delete that
                               ///< failed, leaving the entry stuck (fail loud — §3; keeps the cycle dirty).
    size_t submittedStoreErrors = 0; ///< A flushSubmitted() that failed (ADR-0065 #3). Logged loud by the
                                     ///< caller (a shipped [ERROR] from huntLoopPump, and the verify probe's
                                     ///< drain line), but NOT a cycle failure: the uploads already landed, so
                                     ///< there is nothing to retry.
    bool resumeFailed = false; ///< The engine could not re-enter promiscuous mode after the drain.
};

/**
 * @brief Arbitrates batched wpa-sec uploads against the endless hunt.
 *
 * Construct with the engine it pauses, the queue it drains, the uploader and station-control seams,
 * the wpa-sec key, and the tuning. Wire it as the engine's CaptureReadyObserver, call begin(now)
 * once the engine is running, then tick(now) every app-loop iteration.
 */
class UploadSupervisor : public CaptureReadyObserver {
public:
    /// @param sync Optional cracked-results sync to share each STA window with (ADR-0019 decision #6).
    ///        nullptr on a build with no sync (or in an upload-only test): the supervisor then behaves
    ///        exactly as slice-0018 shipped it.
    /// @param bus Optional surface event bus (ADR-0021). When set, the supervisor publishes DrainStarted
    ///        as it opens a window and DrainCompleted after each cycle, for surfaces (the LED) to react
    ///        to. nullptr in an upload-only test leaves the drain behaviour untouched.
    UploadSupervisor(HuntEngine& engine, CaptureQueue& queue, Uploader& uploader,
                     StationControl& station, const char* wpaSecKey,
                     const UploadSupervisorConfig& config = {}, SyncSession* sync = nullptr,
                     EventBus* bus = nullptr);

    /// Wire an optional window-sharer flushed inside every STA window (ADR-0023): a transmitting
    /// surface (the push webhook) that needs connectivity. Set post-construction, mirroring the
    /// CaptureReadyRelay wiring, so the constructor does not grow a ninth argument. Unset → no flush,
    /// and the drain behaves exactly as slice-0018/0022 shipped it.
    void setNotifier(WindowNotifier& notifier) { notifier_ = &notifier; }

    /// Wire an optional read-only cracked-results lookup (ADR-0059 gate A). When set, the drain drops a
    /// queued capture whose BSSID is already recovered (`isCracked`) instead of re-uploading it to
    /// wpa-sec. Set post-construction, mirroring setNotifier, so the constructor does not grow a ninth
    /// argument. Unset (nullptr) → the exact slice-0018 drain behaviour, every capture uploaded.
    void setCrackedLookup(const CrackedLookup& lookup) { crackedLookup_ = &lookup; }

    /// Wire an optional submitted-set recorder (ADR-0065 gate C). When set, the drain (a) drops a queued
    /// capture whose BSSID is already submitted (`isSubmitted`) — the general form of gate A — and (b)
    /// records each terminal Accepted/Duplicate upload (`markSubmitted`), persisting the cycle's marks
    /// with one `flushSubmitted()`. Set post-construction, mirroring setCrackedLookup. Unset (nullptr) →
    /// the exact pre-gate-C drain behaviour, no submitted state consulted or written.
    void setSubmittedRecorder(SubmittedRecorder& recorder) { submitted_ = &recorder; }

    /// Wire the optional pwncrack second backend (ADR-0109): its upload seam, its API key, and its OWN
    /// submitted set (a second SubmittedManifest instance, decision #4 / §4 #46c). When set, each drained
    /// capture is uploaded to pwncrack (an hc22000 line re-derived from the persisted pcap) as well
    /// as to wpa-sec, in the same STA window, and is removed only once BOTH provisioned backends are
    /// terminal for it (decision #3 / §4 #46b). Set post-construction, mirroring the other seam wiring, so
    /// the constructor stays unchanged for a wpa-sec-only device. Unset, or an empty @p key, leaves the
    /// pwncrack legs off and the drain behaves exactly as it does without this call (decision #7 / §4 #46).
    void setPwncrackBackend(Hc22000Uploader& uploader, const char* key, SubmittedRecorder& submitted) {
        pwncrackUploader_ = &uploader;
        pwncrackKey_ = key;
        pwncrackSubmitted_ = &submitted;
    }

    /// Seed the drain clock and pick up any captures already on flash from a prior run. Call after
    /// the engine has begun and before the first tick().
    void begin(uint32_t nowMs);

    /// Capture-ready seam (app task): serialize and enqueue the handshake. Never changes the radio.
    void onCaptureReady(const CapturedHandshake& handshake) override;

    /// Advance the drain state machine: decide whether to drain, run the settle, and run one cycle.
    void tick(uint32_t nowMs);

    const DrainOutcome& lastDrain() const { return lastDrain_; }
    size_t pendingActivity() const { return activity_; }
    /// Monotonic count of drain cycles run — lets an observer detect each new drain (the outcomes
    /// themselves can be identical), so a device surface / verify can report every cycle, not just one.
    uint32_t drainCount() const { return drainCount_; }

private:
    enum class State { Hunting, Settling };

    /// Whether to open an STA window now: an upload drain is warranted (threshold or time ceiling, past
    /// the backoff) or a cracked-results sync has come due (ADR-0019 decision #6). A sync opens a window
    /// on its own only when nothing else would, rate-limited by the same time ceiling so a persistently
    /// failing sync retries on a cadence, not every tick.
    bool shouldOpenWindow(uint32_t nowMs) const;
    void runDrainCycle(uint32_t nowMs);
    /// Upload every pending capture once, recording counts in @p outcome; return whether the cycle
    /// fully succeeded (every upload terminal, no store error). @p nowMs stamps each new submitted-set
    /// mark (gate C, ADR-0065) recorded on a terminal upload.
    bool drainQueue(DrainOutcome& outcome, uint32_t nowMs);
    /// Whether the pwncrack second backend is wired and enabled. An unset uploader/key or an empty key
    /// disables it (ADR-0109 #7), so a wpa-sec-only device never runs the pwncrack legs.
    bool pwncrackProvisioned() const {
        return pwncrackUploader_ != nullptr && pwncrackKey_ != nullptr && pwncrackKey_[0] != '\0';
    }
    /// Upload one capture's re-derived hc22000 line to pwncrack (ADR-0109) from `pwncrackHandshake_`, which
    /// the caller has already parsed from the persisted pcap for the ADR-0147 re-validation (so the hashline
    /// is built from the same parse, never re-parsed). Returns whether pwncrack is now terminal for this
    /// @p bssid: Accepted, or no hc22000 line to build; false if pwncrack rejected it (keep and retry). On a
    /// terminal accept it marks the pwncrack submitted set and sets @p flushNeeded. Uses the member scratch
    /// buffers so nothing large sits on the drain stack.
    bool uploadToPwncrack(const uint8_t bssid[6], DrainOutcome& outcome, uint32_t nowMs, bool& flushNeeded);
    /// Broadcast the cosmetic HandshakeCaptured fact (identity only) for a successfully enqueued
    /// capture, so surfaces can announce it (ADR-0031, §4 #17). No-op when no bus is wired.
    void publishCaptured(const CapturedHandshake& handshake);

    HuntEngine& engine_;
    CaptureQueue& queue_;
    Uploader& uploader_;
    StationControl& station_;
    const char* wpaSecKey_;
    UploadSupervisorConfig config_;
    SyncSession* sync_;  ///< Optional; the sync shares the drain's STA window (ADR-0019 decision #6).
    EventBus* bus_;      ///< Optional; publishes DrainStarted/DrainCompleted facts for surfaces (ADR-0021).
    WindowNotifier* notifier_ = nullptr;  ///< Optional; flushed inside each STA window (ADR-0023).
    const CrackedLookup* crackedLookup_ = nullptr;  ///< Optional; drops already-cracked captures (ADR-0059).
    SubmittedRecorder* submitted_ = nullptr;  ///< Optional; drops already-submitted captures and records
                                              ///< each terminal upload as submitted (ADR-0065 gate C).
    Hc22000Uploader* pwncrackUploader_ = nullptr;  ///< Optional pwncrack second backend (ADR-0109 #1).
    const char* pwncrackKey_ = nullptr;            ///< pwncrack API key; nullptr/empty disables the backend (#7).
    SubmittedRecorder* pwncrackSubmitted_ = nullptr;  ///< pwncrack's OWN submitted set: a second
                                                      ///< SubmittedManifest instance, not a tag on the first (#4).

    State state_ = State::Hunting;
    size_t activity_ = 0;             ///< Uploadable captures known pending since the last success.
    uint32_t settleUntilMs_ = 0;      ///< When the post-stop() settle elapses (Settling → drain).
    uint32_t lastDrainMs_ = 0;        ///< When the last cycle ran, for the time ceiling.
    uint32_t nextDrainAllowedMs_ = 0; ///< Backoff gate: no cycle before this (decision #7).
    uint32_t nextSyncWindowMs_ = 0;   ///< Earliest a sync-only window may open again (ADR-0019 decision #6).
    uint32_t backoffMs_ = 0;          ///< Current backoff delay; grows on failure, resets on success.
    uint32_t drainCount_ = 0;         ///< Monotonic count of cycles run (drainCount()).
    DrainOutcome lastDrain_;
    uint8_t uploadBuffer_[kMaxSerializedPcapLen];  ///< Read target during a drain; no heap.
    // Drain scratch. Members, not stack locals: the CapturedHandshake alone is a few KB, and putting it on
    // the drain stack would sit under the nested TLS upload and risk overflow (the same reason uploadBuffer_
    // is a member). pwncrackHandshake_ is parsed once per readable capture for the ADR-0147 re-validation
    // (every device) and then reused for the pwncrack hashline when that backend is provisioned (ADR-0109
    // #2); pwncrackLine_ is touched only on a provisioned-pwncrack device.
    CapturedHandshake pwncrackHandshake_;      ///< the persisted pcap re-parsed back to a handshake, for the
                                               ///< drain-time re-validation (ADR-0147, every readable capture)
                                               ///< and then the pwncrack hashline (ADR-0109, when provisioned).
    char pwncrackLine_[kHc22000LineMax] = {};  ///< the hc22000 line derived from it (WPA*02 4-way, or WPA*01 PMKID).
};

}  // namespace sapper
