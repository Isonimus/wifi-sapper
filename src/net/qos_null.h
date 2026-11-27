/**
 * @file qos_null.h
 * @brief Pure 802.11 QoS Null-Data frame construction for quiet-client stimulation (ADR-0132).
 *
 * The hardware-free "build one frame" half of the QoS-Null stimulation path, the data-frame sibling of
 * deauth.h's management-frame builder and pmkid_solicit.h's auth/assoc builders: no `esp_wifi`, no
 * `WiFi`, no `Serial`. Given a target AP BSSID, an observed client MAC to spoof, a PWR_MGT bit, and a
 * sequence number it lays out the fixed 26-byte QoS Null-Data frame a raw-TX seam then transmits. All
 * frame construction lives here on the native lane, host-unit-tested (ADR-0004 lane 1), so the byte
 * layout is proved with no radio (the write-side purity of §4 invariant #8/#15).
 *
 * A QoS Null-Data frame is a *data* frame (type 2, subtype 12), so 802.11w does not protect it and it
 * rides the unpatched `esp_wifi_80211_tx` path: no `ieee80211_raw_frame_sanity_check` WEAK override is
 * involved (unlike the management-frame deauth/solicit path), so §4 invariant #52 and the pinned-libs
 * lock are untouched. The raw-TX capability that puts these bytes on the air is the shared device seam
 * (raw_transmitter.h), gated at runtime by the operator's default-off QoS-Null arm (ADR-0132, §4 #16).
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace sapper {

/// The fixed on-air length of a QoS Null-Data frame: a 24-byte data header (3 addresses, ToDS=1) plus a
/// 2-byte QoS Control field and a zero-length body; no FCS (the radio appends it). (ADR-0132)
constexpr size_t kQosNullFrameLen = 26;

/**
 * @brief Build a QoS Null-Data frame (type 2, subtype 12) into @p out for mechanism (3) (ADR-0132).
 *
 * Lays out the client-to-AP triplet: frame-control octet 0 = 0xC8 (version 0, data type, QoS-Null
 * subtype), octet 1 = ToDS=1/FromDS=0 with PWR_MGT set per @p pwrMgt; duration 0; Addr1 (RA) = @p bssid,
 * Addr2 (TA) = @p client (the spoofed associated station), Addr3 (DA) = @p bssid; sequence control =
 * (@p seqNo masked to 12 bits) << 4 with fragment 0, little-endian; QoS Control = 0x0000 (TID 0); no body.
 *
 * @return kQosNullFrameLen on success, or 0 if any pointer is null or @p cap is smaller than
 *         kQosNullFrameLen (fail loud; nothing is written). A short data frame is a silently wrong
 *         actuation, never truncated (quality bar §3), as for buildDeauthFrame.
 */
size_t buildQosNullFrame(uint8_t* out, size_t cap, const uint8_t bssid[6], const uint8_t client[6],
                         bool pwrMgt, uint16_t seqNo);

}  // namespace sapper
