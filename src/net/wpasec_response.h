/**
 * @file wpasec_response.h
 * @brief Pure, host-tested classification of wpa-sec's upload response (ADR-0017 decision #2, ADR-0076).
 *
 * wpa-sec replies with hcxpcapngtool's verbose summary, and that summary's wording is not stable across
 * hcx versions, so the classifier recognizes two EAPOL success shapes (ADR-0138):
 *   - legacy: "EAPOL pairs written to 22000 hash file...: N" (and the sibling "PMKID(s) written to 22000
 *     hash file...: N"), where hcx prints the label whether N is 0 or not, so success is the **count**
 *     (>= 1), never the label's presence — classifying on the label alone false-accepts a 0-result upload;
 *   - hcxpcapngtool 6.x: "EAPOL pairs (total)......: N" (the legacy "...written to 22000 hash file" EAPOL
 *     line is gone; sibling adversary measured this on wpa-sec.stanev.org:443, 2026-12-16, hcx 6.3.5), also
 *     count-based (>= 1).
 * The 6.x PMKID success is instead a presence marker, "PMKID written to 22000 hash file" (no inline
 * count), which hcx emits only when it wrote >= 1 PMKID and never for zero, so presence is a valid accept
 * there (ADR-0138); it is distinct from the legacy count-bearing "PMKID(s) written to 22000 hash file...: N".
 * A duplicate is terminal success; everything else (including "No valid handshakes/PMKIDs found", all-zero
 * counts, and a truncated read) is Rejected — kept and retried, never assumed success (quality bar §3).
 *
 * The classifier is **streaming** (ADR-0076): it consumes the reply in arbitrary chunks and reaches its
 * verdict with O(1) state, holding no buffer sized to the response. This is why: on the no-PSRAM
 * ESP32-S3 the former whole-reply `new char[16384]` failed under TLS memory pressure (largest contiguous
 * block measured at 7668 B), misclassifying every reply Rejected so no capture was ever marked submitted.
 * Streaming removes the allocation. The device wrapper (uploader_wpasec.cpp) reads the TLS bytes into a
 * small fixed stack buffer and feeds them here; the logic carries no protocol-transport concern.
 *
 * Hardware-free so it is unit-tested against real captured wpa-sec responses on the native lane
 * (test/test_wpasec_response, ADR-0004 lane 1), including every chunk-boundary split (a verdict must not
 * depend on how TLS happened to split the bytes).
 */
#pragma once

#include <cstddef>

#include "net/uploader.h"

namespace sapper {
namespace detail {

/**
 * Streaming KMP substring matcher over one fixed token (the token must outlive the matcher). Correct for
 * **any** token, including one whose prefix recurs within itself (e.g. "already in database", where the
 * repeated 'a' makes a naive first-char restart silently miss a real occurrence that follows a partial
 * match). O(token) state, O(1) amortized per byte. `feed` returns true when the token completes.
 */
struct TokenMatcher {
    void init(const char* token);  ///< set the token and build its KMP failure table.
    bool feed(char c);             ///< true when the token completes at this byte.
    void reset() { matched = 0; }

    /// Fixed cap for the failure table; the call-site tokens are compile-time literals under it (asserted
    /// at the ctor call sites, the longest being the 32-char "PMKID written to 22000 hash file"). It bounds
    /// the per-matcher state so nothing scales with the reply.
    static constexpr size_t kMaxToken = 40;
    const char* token = nullptr;
    size_t len = 0;
    size_t failure[kMaxToken] = {};
    size_t matched = 0;
};

}  // namespace detail

/**
 * Streaming classifier for a wpa-sec upload reply. Feed the response body in any number of chunks of any
 * size (`feed`), then read the verdict (`result`). O(1) state: two fixed-token matchers, a tiny per-line
 * count state machine, and a bounded integer accumulator — no buffer proportional to the reply.
 *
 * Contract (ADR-0017 #2, extended by ADR-0138): Duplicate on "already in database" (outranks Accepted
 * when both appear, in any order); Accepted on any of a "written to 22000 hash file" line or an
 * "EAPOL pairs (total)" line whose count parses >= 1, or the presence of the 6.x "PMKID written to 22000
 * hash file" marker; everything else Rejected. Duplicate is terminal (`terminal()` true once seen, so a
 * reader may stop early); Accepted is only latched, never terminal, so a later dedup line still wins.
 */
class WpaSecResponseClassifier {
public:
    WpaSecResponseClassifier();

    /// Consume the next @p len bytes of the response body. Safe across arbitrary chunk boundaries.
    void feed(const char* data, size_t len);

    /// The verdict given everything fed so far (Duplicate > Accepted > Rejected).
    UploadResult result() const;

    /// True once a terminal verdict (Duplicate) is reached — the reader may stop consuming.
    bool terminal() const { return duplicate_; }

private:
    void feedChar(char c);

    /// Where the per-line written-count scan is: matching the label, skipping to the first digit on the
    /// line after it, or accumulating that digit run.
    enum class WrittenState { Scanning, AfterLabel, ReadingCount };

    detail::TokenMatcher dupMatcher_;      ///< matches "already in database" anywhere (outranks, terminal).
    detail::TokenMatcher writtenMatcher_;  ///< legacy "written to 22000 hash file" label: opens a count scan.
    detail::TokenMatcher pairsTotalMatcher_;  ///< hcx 6.x "EAPOL pairs (total)" label: opens a count scan (ADR-0138).
    detail::TokenMatcher pmkidMatcher_;    ///< hcx 6.x "PMKID written to 22000 hash file" presence accept (ADR-0138).
    WrittenState writtenState_ = WrittenState::Scanning;
    unsigned countValue_ = 0;              ///< the digit run after a matched label (bounded; only >= 1 matters).
    bool duplicate_ = false;
    bool accepted_ = false;
};

/// Classify a complete wpa-sec response body (NUL-terminated). A thin wrapper over the streaming
/// classifier (one implementation, DRY): feeds the whole string once and returns the verdict.
UploadResult classifyWpaSecResponse(const char* response);

}  // namespace sapper
