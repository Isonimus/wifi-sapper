/**
 * @file frame_builders.h
 * @brief Header-only 802.11 frame builders for the capture-core native tests (ADR-0009).
 *
 * Assemble the minimal beacon and EAPOL-Key data frames the pure parser reads, so each test states
 * the frame it feeds in named terms (which BSSID, which handshake message) rather than a wall of
 * hex. Shared by test_eapol, test_handshake_collector, and test_pcap (rule of three). Header-only
 * and included by relative path, so it needs no extra include-path or build-src wiring.
 */
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace sapper_test {

// EAPOL-Key Information bit values, big-endian in the frame. The four pairwise messages differ only
// in these flags (see identifyMessage): M1 Ack; M2 MIC; M3 Ack+MIC+Install+Secure; M4 MIC+Secure.
constexpr uint16_t kKiPairwise = 0x0008;
constexpr uint16_t kKiInstall = 0x0040;
constexpr uint16_t kKiAck = 0x0080;
constexpr uint16_t kKiMic = 0x0100;
constexpr uint16_t kKiSecure = 0x0200;

constexpr uint16_t kKeyInfoM1 = kKiPairwise | kKiAck;
constexpr uint16_t kKeyInfoM2 = kKiPairwise | kKiMic;
constexpr uint16_t kKeyInfoM3 = kKiPairwise | kKiAck | kKiMic | kKiInstall | kKiSecure;
constexpr uint16_t kKeyInfoM4 = kKiPairwise | kKiMic | kKiSecure;

/// Build a beacon frame advertising @p ssid for @p bssid. A hidden network is an empty @p ssid. When
/// @p channel is >= 0 a DS Parameter Set IE (id 3) carrying it is appended after the SSID, so a test
/// can exercise beaconChannel; the default of -1 omits it (a beacon with no DS Parameter Set).
/// @p encrypted sets the Capability Information Privacy bit — the default, since this is a WPA-capture
/// suite whose APs are meant to be captured; pass false to build an open network (exercises ADR-0063).
inline std::vector<uint8_t> buildBeacon(const uint8_t bssid[6], const std::string& ssid,
                                        int channel = -1, bool encrypted = true) {
    std::vector<uint8_t> f(24, 0);
    f[0] = 0x80;  // FC: management / beacon.
    std::memset(&f[4], 0xFF, 6);          // Addr1: broadcast destination.
    std::memcpy(&f[10], bssid, 6);        // Addr2: source = BSSID.
    std::memcpy(&f[16], bssid, 6);        // Addr3: BSSID.
    f.insert(f.end(), 12, 0);             // Fixed body: timestamp + interval + capability.
    if (encrypted) f[34] |= 0x10;         // Capability Privacy bit (low octet, offset 34): encrypted BSS.
    f.push_back(0x00);                    // SSID element id.
    f.push_back(static_cast<uint8_t>(ssid.size()));
    f.insert(f.end(), ssid.begin(), ssid.end());
    if (channel >= 0) {
        f.push_back(0x03);                                    // DS Parameter Set element id.
        f.push_back(0x01);                                    // length: one octet.
        f.push_back(static_cast<uint8_t>(channel));           // the AP's operating channel.
    }
    return f;
}

/// The Protected-Management-Frames tier an RSN IE advertises, for withRsnPmf (ADR-0126 / adversary:ADR-0153).
enum class RsnPmf { None, Capable, Required };

/// Append an RSN Information Element (id 48) to @p beacon advertising @p pmf through its RSN Capabilities
/// MFPR (bit 6) / MFPC (bit 7) bits, over a minimal CCMP-group / CCMP-pairwise / PSK-AKM body (the exact
/// variable-length suite lists the PMF walk must step over to reach RSN Capabilities). Returns the extended
/// frame so a test builds "a beacon that advertises PMF-Required" in named terms. @p omitCaps leaves the RSN
/// Capabilities field off entirely (a minimal RSN IE), exercising the "field absent -> None" path.
inline std::vector<uint8_t> withRsnPmf(std::vector<uint8_t> beacon, RsnPmf pmf, bool omitCaps = false) {
    std::vector<uint8_t> body;
    body.push_back(0x01);
    body.push_back(0x00);  // Version 1.
    const uint8_t ccmp[4] = {0x00, 0x0F, 0xAC, 0x04};
    body.insert(body.end(), ccmp, ccmp + 4);  // Group cipher suite: CCMP.
    body.push_back(0x01);
    body.push_back(0x00);                      // Pairwise suite count: 1.
    body.insert(body.end(), ccmp, ccmp + 4);  // Pairwise suite: CCMP.
    const uint8_t psk[4] = {0x00, 0x0F, 0xAC, 0x02};
    body.push_back(0x01);
    body.push_back(0x00);                    // AKM suite count: 1.
    body.insert(body.end(), psk, psk + 4);  // AKM suite: PSK.
    if (!omitCaps) {
        uint8_t capsLow = 0;
        // A Required AP is also Capable, so Required sets both bits (as a real 802.11w AP does); the decoder
        // reads MFPR first, so this still classifies as Required.
        if (pmf == RsnPmf::Required) capsLow |= 0x40;                               // MFPR (bit 6).
        if (pmf == RsnPmf::Required || pmf == RsnPmf::Capable) capsLow |= 0x80;     // MFPC (bit 7).
        body.push_back(capsLow);
        body.push_back(0x00);  // RSN Capabilities high octet (no bits of interest).
    }
    beacon.push_back(0x30);                                 // RSN IE element id (48).
    beacon.push_back(static_cast<uint8_t>(body.size()));    // RSN IE length.
    beacon.insert(beacon.end(), body.begin(), body.end());
    return beacon;
}

/// Build a minimal 802.11 **data** frame (no payload) between @p bssid and @p station, for the
/// observed-client count (ADR-0128). @p fromAp true = AP→station (From-DS: Addr1 station, Addr2 BSSID);
/// false = station→AP (To-DS: Addr1 BSSID, Addr2 station). A 24-byte header with no body is a valid
/// Null-data frame, which is exactly the keepalive an idle client emits, so it is the honest minimal
/// case for "a station exchanged data with this AP". Addr3 is the BSSID, as in an infrastructure frame.
inline std::vector<uint8_t> buildDataFrame(const uint8_t bssid[6], const uint8_t station[6], bool fromAp) {
    std::vector<uint8_t> f(24, 0);
    f[0] = 0x08;                  // FC octet 0: data frame (type 2, subtype 0).
    f[1] = fromAp ? 0x02 : 0x01;  // From-DS or To-DS.
    if (fromAp) {
        std::memcpy(&f[4], station, 6);   // Addr1: destination = station.
        std::memcpy(&f[10], bssid, 6);    // Addr2: BSSID.
    } else {
        std::memcpy(&f[4], bssid, 6);     // Addr1: BSSID.
        std::memcpy(&f[10], station, 6);  // Addr2: source = station.
    }
    std::memcpy(&f[16], bssid, 6);        // Addr3: BSSID.
    return f;
}

/// Build an EAPOL-Key data frame for @p bssid carrying @p keyInfo. @p fromAp true = AP→client
/// (From-DS, BSSID in Addr2); false = client→AP (To-DS, BSSID in Addr1). @p extraKeyDataLen pads the
/// EAPOL body past the 99-byte minimum (default 0) so a test can build a large-but-valid M2 near
/// kMaxFrameLen; the 2-byte EAPOL length field is set consistently with the padded size.
/// @p replayCounter sets the 8-byte big-endian EAPOL-Key replay counter (default 0) so a test can
/// build a matched or mismatched M1/M2 pair (ADR-0115).
inline std::vector<uint8_t> buildEapol(const uint8_t bssid[6], const uint8_t client[6],
                                       uint16_t keyInfo, bool fromAp, size_t extraKeyDataLen = 0,
                                       uint64_t replayCounter = 0) {
    std::vector<uint8_t> f(24, 0);
    f[0] = 0x08;  // FC: data frame.
    f[1] = fromAp ? 0x02 : 0x01;  // From-DS or To-DS.
    if (fromAp) {
        std::memcpy(&f[4], client, 6);   // Addr1: destination = client.
        std::memcpy(&f[10], bssid, 6);   // Addr2: BSSID.
    } else {
        std::memcpy(&f[4], bssid, 6);    // Addr1: BSSID.
        std::memcpy(&f[10], client, 6);  // Addr2: source = client.
    }
    std::memcpy(&f[16], bssid, 6);       // Addr3.

    // LLC/SNAP header carrying the EAPOL EtherType, at offset 24.
    const uint8_t snap[8] = {0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8E};
    f.insert(f.end(), snap, snap + 8);

    // EAPOL-Key body: 99 bytes (the parser's minimum) plus optional key-data padding. Header: version,
    // type=Key(3), length; then key descriptor(0x02 = WPA2) and the Key Information field.
    std::vector<uint8_t> eapol(99 + extraKeyDataLen, 0);
    const size_t bodyLen = eapol.size() - 4;              // EAPOL body length (excludes the 4-byte header).
    eapol[0] = 0x02;                                       // EAPOL version.
    eapol[1] = 0x03;                                       // EAPOL type: Key.
    eapol[2] = static_cast<uint8_t>(bodyLen >> 8);        // EAPOL body length (big-endian).
    eapol[3] = static_cast<uint8_t>(bodyLen & 0xFF);
    eapol[4] = 0x02;                                       // Key descriptor type: WPA2.
    eapol[5] = static_cast<uint8_t>(keyInfo >> 8);         // Key Information (big-endian).
    eapol[6] = static_cast<uint8_t>(keyInfo & 0xFF);
    for (int i = 0; i < 8; ++i) {                          // Replay counter (8 bytes, big-endian) at offset 9.
        eapol[9 + i] = static_cast<uint8_t>((replayCounter >> (8 * (7 - i))) & 0xFF);
    }
    f.insert(f.end(), eapol.begin(), eapol.end());
    return f;
}

/// Build an EAPOL-Key M1 (AP->client) whose Key Data carries a single PMKID KDE
/// (`DD 14 00-0F-AC 04 <16-byte pmkid>`), the clientless-PMKID M1 (ADR-0110). Addr1 is @p client,
/// the station the AP addressed M1 to (the hashcat WPA*01 PMKID STA). Built on buildEapol so the
/// 802.11/EAPOL framing stays single-sourced; only the Key Data Length field and the KDE are poked
/// in. Shared by test_hc22000 and test_handshake_collector (the support header's rule-of-three role).
inline std::vector<uint8_t> buildPmkidM1(const uint8_t bssid[6], const uint8_t client[6],
                                         const uint8_t pmkid[16]) {
    constexpr uint16_t kKdeLen = 22;  // tag(1) + len(1) + OUI(3) + type(1) + pmkid(16)
    std::vector<uint8_t> f = buildEapol(bssid, client, kKeyInfoM1, true, kKdeLen);
    // The EAPOL header sits at frame offset 32 (24-byte MAC header + 8-byte LLC/SNAP). The Key Data
    // Length field is at EAPOL offset 97 and the Key Data at EAPOL offset 99 (mirrors hc22000.cpp /
    // net/pmkid offsets: key-data-length 93 + the 4-byte EAPOL header = 97).
    constexpr size_t kEapolAt = 32;
    constexpr size_t kKeyDataLenAt = kEapolAt + 97;
    constexpr size_t kKeyDataAt = kEapolAt + 99;
    f[kKeyDataLenAt] = 0x00;
    f[kKeyDataLenAt + 1] = kKdeLen;  // Key Data Length = 22 (the single KDE).
    f[kKeyDataAt + 0] = 0xDD;        // KDE tag: vendor-specific.
    f[kKeyDataAt + 1] = 0x14;        // KDE length = 20 (OUI(3)+type(1)+pmkid(16)).
    f[kKeyDataAt + 2] = 0x00;        // OUI 00-0F-AC.
    f[kKeyDataAt + 3] = 0x0F;
    f[kKeyDataAt + 4] = 0xAC;
    f[kKeyDataAt + 5] = 0x04;        // KDE type 4 = PMKID.
    std::memcpy(&f[kKeyDataAt + 6], pmkid, 16);
    return f;
}

}  // namespace sapper_test
