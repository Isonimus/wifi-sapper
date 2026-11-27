/**
 * @file eapol.h
 * @brief Pure 802.11 / EAPOL frame reading for handshake capture (ADR-0009).
 *
 * The hardware-free "read one frame" half of the capture core: no `esp_wifi`, no `WiFi`, no
 * `Serial`. Given a raw 802.11 frame as a promiscuous sniffer would hand it over, it answers the
 * questions the accumulator needs — is this a beacon, whose BSSID is it, where is the EAPOL
 * payload, and which 4-way-handshake message is it. Host-unit-tested (ADR-0004 lane 1); the
 * constants and bit logic are carried from `../adversary/src/modules/capture/handshake_capture.cpp`
 * and rebuilt as free functions so a test calls them with no instance (ADR-0009 decision #1).
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace sapper {

/// Which message of the WPA/WPA2 4-way handshake an EAPOL-Key frame carries. `Unknown` covers a
/// group-key frame, a malformed frame, or anything that is not one of the four pairwise messages.
enum class HandshakeMessage : uint8_t {
    Unknown = 0,
    M1,  ///< AP → client: ANonce (Pairwise + Ack).
    M2,  ///< Client → AP: SNonce + MIC (Pairwise + MIC).
    M3,  ///< AP → client: ANonce + MIC + Install (Pairwise + Ack + MIC + Install + Secure).
    M4,  ///< Client → AP: MIC confirmation (Pairwise + MIC + Secure).
};

/// The decoded EAPOL-Key **Key Information** field (2 bytes, big-endian). Only the bits the
/// message-identification logic reads are surfaced; the rest of the field is not consulted.
struct EapolKeyInfo {
    uint8_t keyDescVer;  ///< Key descriptor version (bits 0-2): 1=HMAC-MD5, 2=HMAC-SHA1, 3=AES-CMAC.
    bool pairwise;       ///< Pairwise key (vs group key).
    bool install;        ///< Install-key flag.
    bool keyAck;         ///< Key ACK (AP → client).
    bool keyMic;         ///< Message carries a MIC.
    bool secure;         ///< Secure bit set.
};

// The largest 802.11 frame the capture core stores or inspects. Matches the reference's largest
// buffer (M3 with encrypted key data, and its beacon cap). A frame past this is rejected, never
// truncated — a truncated frame in a pcap is a silently corrupt capture (quality bar §3).
constexpr size_t kMaxFrameLen = 512;

/// Whether @p frame is a beacon management frame (type 0 / subtype 8). Needs the first FC octet;
/// the two low bits are the protocol version and are masked off.
bool isBeacon(const uint8_t* frame, uint16_t len);

/// Whether @p frame is a **data** frame (Frame Control type 2), any subtype — a plain data frame, a
/// Null-data keepalive, or a QoS variant alike. Reads only the type bits (2-3) of the first FC octet,
/// so every data subtype counts and no management or control frame does. Used to gate observed-client
/// counting to the frames that actually prove a station is exchanging traffic with a BSSID (ADR-0128);
/// the DS-direction station/BSSID of such a frame are then read by stationMac()/frameBssid().
bool isDataFrame(const uint8_t* frame, uint16_t len);

/**
 * @brief Pointer to the 6-byte BSSID inside @p frame, or nullptr if @p frame is too short.
 *
 * Which address field holds the BSSID depends on the To-DS / From-DS bits (FC octet 1): a
 * client→AP data frame carries it in Addr1, an AP→client frame in Addr2, and a management frame
 * (To-DS=From-DS=0, e.g. a beacon) or IBSS frame in Addr3.
 */
const uint8_t* frameBssid(const uint8_t* frame, uint16_t len);

/**
 * @brief Copy a beacon's SSID into @p out (33 bytes: 32 octets + NUL), returning true if an SSID
 *        element was present.
 *
 * Walks the tagged-parameter IE list after the fixed beacon body. A hidden SSID (zero-length
 * element) yields an empty string and still returns true; a frame with no SSID IE or a malformed
 * IE list returns false. @p out is always NUL-terminated.
 */
bool beaconSsid(const uint8_t* frame, uint16_t len, char (&out)[33]);

/**
 * @brief The AP's operating channel from a beacon's DS Parameter Set element, or 0 if unknown.
 *
 * Reads the DS Parameter Set IE (element id 3, one octet) — the AP's own statement of its channel,
 * which is authoritative even when the beacon was heard on an adjacent channel during a sweep. A
 * beacon with no DS Parameter Set IE, or a malformed one, returns 0 (unknown) rather than a guessed
 * channel: a wrong channel is a silently-corrupt record later work would act on (ADR-0013).
 */
uint8_t beaconChannel(const uint8_t* frame, uint16_t len);

/**
 * @brief Whether a beacon advertises an **open** (unencrypted) BSS, from its Privacy bit.
 *
 * Reads bit 4 (0x10) of the 2-octet Capability Information field in the fixed beacon body: clear = open,
 * set = any encrypted BSS (WEP/WPA/WPA2/WPA3). This one bit tells open from encrypted for every WPA
 * generation, so it never mis-reads a WPA network as open (ADR-0063) — unlike RSN-IE parsing, which
 * would false-skip a pure-WPA1-only AP. Assumes a beacon the caller has already classified (like
 * beaconChannel/beaconSsid). A frame too short to hold the capability field returns false (undecidable
 * → not open → still a capture target): the read fails toward capturing, never toward skipping.
 */
bool beaconIsOpen(const uint8_t* frame, uint16_t len);

/// Whether a beacon's RSN IE advertises Protected Management Frames, and how strongly (ADR-0126). The
/// tier the hunt acts on is `Required`: an AP that mandates PMF drops any unprotected management frame
/// claiming a station's address, so a spoofed deauth never forces the reassociation we need there.
enum class PmfStatus : uint8_t {
    None = 0,  ///< PMF not advertised (no RSN IE, no RSN Capabilities field, or both MFPR/MFPC clear).
    Capable,   ///< MFPC set, MFPR clear: PMF supported but optional, so an unprotected deauth still lands.
    Required,  ///< MFPR set: PMF mandatory; an unprotected deauth is dropped, so the burst is wasted.
};

/**
 * @brief The Protected-Management-Frames tier a beacon advertises, from its RSN IE RSN Capabilities field.
 *
 * Reads the RSN Information Element (id 48) MFPR (Management Frame Protection Required, bit 6) and MFPC
 * (Capable, bit 7) bits (adversary:ADR-0153). The field sits past two variable-length cipher/AKM suite
 * lists, so the walk is length-driven and bounds-checked at every step. Anything it cannot fully decode
 * (no RSN IE, a minimal RSN IE with no RSN Capabilities field, a truncated or malformed IE) returns
 * `None`: the undecidable case fails toward "not required", so an armed deauth is still *attempted* (the
 * unchanged pre-ADR-0126 behaviour) and a legitimate deauth is never wrongly suppressed. Assumes a beacon
 * the caller has already classified (like beaconChannel/beaconSsid/beaconIsOpen).
 */
PmfStatus beaconPmf(const uint8_t* frame, uint16_t len);

/**
 * @brief Pointer to the 6-byte **station** (non-AP) MAC inside @p frame, or nullptr.
 *
 * The DS-direction complement of frameBssid(): where frameBssid returns the AP's address, this
 * returns the client's. A client->AP data frame (To-DS) carries the station as the source (Addr2),
 * an AP->client frame (From-DS) as the destination (Addr1). A management/beacon or IBSS/WDS frame
 * has no single infrastructure station and returns nullptr. Used to pair a handshake's M1 (From-DS,
 * station = Addr1) with its M2 (To-DS, station = Addr2) so both are confirmed to belong to one
 * exchange before the capture is treated as valid (ADR-0115).
 */
const uint8_t* stationMac(const uint8_t* frame, uint16_t len);

/**
 * @brief Read an EAPOL-Key frame's 8-byte big-endian replay counter into @p out.
 *
 * @p eapol points at the EAPOL header (as locateEapol returns). The counter sits at EAPOL offset 9
 * (after the 4-byte header, the 1-byte descriptor type, the 2-byte Key Information, and the 2-byte
 * key length). Returns false (and leaves @p out 0) when @p eapolLen is too short to hold it, so a
 * truncated frame fails closed rather than reading past its end (quality bar §3). M2 echoes M1's
 * replay counter within one 4-way exchange, which the pairing check in ADR-0115 relies on.
 */
bool eapolReplayCounter(const uint8_t* eapol, uint16_t eapolLen, uint64_t& out);

/**
 * @brief Locate the EAPOL payload inside an 802.11 data frame.
 *
 * Scans for the LLC/SNAP header `AA AA 03 00 00 00 88 8E` (the 802.11 header is 24-30 bytes, so
 * the SNAP header sits at a variable offset). Returns a pointer to the first EAPOL byte and writes
 * its length to @p eapolLen, or nullptr if the SNAP/EAPOL EtherType is not found.
 */
const uint8_t* locateEapol(const uint8_t* frame, uint16_t len, uint16_t& eapolLen);

/// Decode the Key Information bit field.
EapolKeyInfo parseKeyInfo(uint16_t keyInfo);

/**
 * @brief Identify which handshake message an EAPOL payload carries (ADR-0009 decision #1).
 *
 * @p eapol points at the EAPOL header (as returned by locateEapol). Returns `Unknown` for a frame
 * too short to be an EAPOL-Key, a non-Key EAPOL type, an unrecognised key-descriptor type, or a
 * Key-Information bit combination that is not one of the four pairwise messages.
 */
HandshakeMessage identifyMessage(const uint8_t* eapol, uint16_t eapolLen);

}  // namespace sapper
