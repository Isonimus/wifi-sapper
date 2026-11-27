/**
 * @file btm.h
 * @brief Pure 802.11v WNM BSS Transition Management Request frame construction (ADR-0134).
 *
 * The hardware-free "build one frame" half of the BTM steering path, the fourth capture-window frame
 * builder beside deauth.h (management deauth/disassoc), pmkid_solicit.h (auth/assoc) and qos_null.h
 * (data QoS-Null): no `esp_wifi`, no `WiFi`, no `Serial`. Given a target AP BSSID, a (bogus) candidate
 * BSSID, the target channel, and a dialog token it lays out the fixed 46-byte broadcast BTM Request a
 * raw-TX seam then transmits. All frame construction lives here on the native lane, host-unit-tested
 * (ADR-0004 lane 1), so the byte layout is proved with no radio (the write-side purity of §4 #8/#15).
 *
 * A BTM Request is a robust *management* action frame (WNM, Category 10 / Action 7), so unlike the
 * QoS-Null *data* frame it rides the PATCHED `esp_wifi_80211_tx` management path through the shared
 * raw_transmitter.h seam: the `ieee80211_raw_frame_sanity_check` WEAK override deauth already depends on
 * (§4 #52, ADR-0124). It therefore shares deauth's pinned-libs weak-symbol dependency and adds no new
 * one (ADR-0134 decision 2). The capability is gated at runtime by the operator's default-off BTM arm
 * (ADR-0134, §4 #16 refined to four flags), and the injector fires it only on a PMF-Required target.
 *
 * Experimental: whether a spoofed, unprotected BTM Request survives PMF on any real client stack is
 * unproven everywhere (adversary:ADR-0153). This module builds the bytes; whether they make a client
 * roam is the open on-air question carried in the LEDGER, not a claim made here.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace sapper {

/// The fixed on-air length of the BTM Request this builder emits (ADR-0134): a 24-byte management header,
/// the 7-byte WNM BSS Transition Management Request fixed body, and one 15-byte tag-52 Neighbor Report
/// element (2-byte header + 13-byte body); no FCS (the radio appends it).
constexpr size_t kBtmFrameLen = 46;

/**
 * @brief Build a broadcast 802.11v WNM BTM Request (Category 10, Action 7) into @p out (ADR-0134).
 *
 * Lays out the steering frame: FC octet 0 = 0xD0 (version 0, management type, Action subtype), octet 1 =
 * 0; duration 0; Addr1 (DA) = broadcast, Addr2 (SA) = Addr3 (BSSID) = @p bssid (spoofed from the AP);
 * sequence control 0. WNM body: Category 10, Action 7, Dialog Token = @p dialogToken, Request Mode =
 * Preferred Candidate List Included | Disassociation Imminent, a little-endian Disassociation Timer, a
 * Validity Interval. Then one tag-52 Neighbor Report element whose body is @p candidate (6) + BSSID Info
 * (4, zero) + Operating Class (2.4 GHz) + Channel Number (@p channel) + PHY Type.
 *
 * @param candidate The bogus candidate BSSID the AP appears to steer clients toward (the caller derives
 *        it, e.g. the target BSSID with its locally-administered bit flipped, so it is distinct from the
 *        real AP). No decoy BSS backs it; a client that honours the steer reassociates to the real AP.
 * @param dialogToken A nonzero request identifier echoed back by a responding station.
 * @return kBtmFrameLen on success, or 0 if any pointer is null or @p cap is smaller than kBtmFrameLen
 *         (fail loud; nothing is written). A short management frame is a silently wrong actuation, never
 *         truncated (quality bar §3), as for buildDeauthFrame.
 */
size_t buildBtmRequestFrame(uint8_t* out, size_t cap, const uint8_t bssid[6], const uint8_t candidate[6],
                            uint8_t channel, uint8_t dialogToken);

}  // namespace sapper
