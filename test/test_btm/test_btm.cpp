/**
 * @file test_btm.cpp
 * @brief Native unit tests for the pure 802.11v BTM Request frame builder (slice-0135, ADR-0134).
 *
 * Proves the exact 46-byte WNM BSS Transition Management Request layout: the management Action header
 * (broadcast DA, BSSID source/A3), the Category=10 / Action=7 body, the Request Mode bit mask, the
 * little-endian Disassociation Timer, the Validity Interval, and the tag-52 Neighbor Report element
 * (candidate BSSID, Operating Class, Channel, PHY Type), plus fail-closed on a null pointer / undersized
 * buffer. The whole proof for this pure layer, no radio (project CLAUDE.md §3). A reordered field or a
 * wrong FC byte silently stops the steer working on hardware, so the byte layout is the load-bearing
 * artifact.
 */
#include <unity.h>

#include <cstring>

#include "net/btm.h"

using namespace sapper;

static const uint8_t kBssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t kCandidate[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};  // the LAA-flipped BSSID.
static constexpr uint8_t kChannel = 6;
static constexpr uint8_t kDialogToken = 0x2A;

void setUp(void) {}
void tearDown(void) {}

// The management header: FC0=0xD0 (mgmt/Action), FC1=0, duration 0, DA=broadcast, SA=A3=BSSID, seq 0.
void test_btm_management_header(void) {
    uint8_t frame[kBtmFrameLen];
    const size_t n = buildBtmRequestFrame(frame, sizeof(frame), kBssid, kCandidate, kChannel, kDialogToken);
    TEST_ASSERT_EQUAL_UINT(kBtmFrameLen, n);

    TEST_ASSERT_EQUAL_UINT8(0xD0, frame[0]);  // FC0: version 0, management type, Action subtype.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[1]);  // FC1: no flags.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[2]);  // duration.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[3]);
    const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(broadcast, &frame[4], 6);  // Addr1 (DA) = broadcast.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kBssid, &frame[10], 6);    // Addr2 (SA) = BSSID (spoofed from the AP).
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kBssid, &frame[16], 6);    // Addr3 (BSSID) = BSSID.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[22]);  // sequence control low.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[23]);  // sequence control high.
}

// The WNM fixed body: Category=10, Action=7, the echoed dialog token, the request mode, and validity.
void test_btm_wnm_body(void) {
    uint8_t frame[kBtmFrameLen];
    buildBtmRequestFrame(frame, sizeof(frame), kBssid, kCandidate, kChannel, kDialogToken);

    TEST_ASSERT_EQUAL_UINT8(0x0A, frame[24]);        // Category = WNM (10).
    TEST_ASSERT_EQUAL_UINT8(0x07, frame[25]);        // Action = BSS Transition Management Request (7).
    TEST_ASSERT_EQUAL_UINT8(kDialogToken, frame[26]);  // Dialog Token echoed verbatim.
    // Request Mode: Preferred Candidate List Included (bit 0) | Disassociation Imminent (bit 2) = 0x05.
    TEST_ASSERT_EQUAL_UINT8(0x05, frame[27]);
    TEST_ASSERT_BITS_HIGH(0x01, frame[27]);  // Preferred Candidate List Included.
    TEST_ASSERT_BITS_HIGH(0x04, frame[27]);  // Disassociation Imminent.
    TEST_ASSERT_BITS_LOW(0x02, frame[27]);   // Abridged NOT set.
    TEST_ASSERT_EQUAL_UINT8(0xFF, frame[30]);  // Validity Interval.
}

// The Disassociation Timer is a 2-byte little-endian TU count (200 == 0x00C8 -> 0xC8, 0x00).
void test_disassoc_timer_little_endian(void) {
    uint8_t frame[kBtmFrameLen];
    buildBtmRequestFrame(frame, sizeof(frame), kBssid, kCandidate, kChannel, kDialogToken);
    TEST_ASSERT_EQUAL_UINT8(0xC8, frame[28]);  // low byte.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[29]);  // high byte.
}

// The tag-52 Neighbor Report element: tag, length 13, candidate BSSID, zero BSSID Info, 2.4 GHz operating
// class, the target channel, and a PHY type.
void test_neighbor_report_ie(void) {
    uint8_t frame[kBtmFrameLen];
    buildBtmRequestFrame(frame, sizeof(frame), kBssid, kCandidate, kChannel, kDialogToken);

    TEST_ASSERT_EQUAL_UINT8(52, frame[31]);                 // tag 52 (Neighbor Report).
    TEST_ASSERT_EQUAL_UINT8(13, frame[32]);                 // body length (6+4+1+1+1).
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kCandidate, &frame[33], 6);  // candidate BSSID verbatim.
    const uint8_t zeroInfo[4] = {0, 0, 0, 0};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(zeroInfo, &frame[39], 4);  // BSSID Info: no capabilities asserted.
    TEST_ASSERT_EQUAL_UINT8(81, frame[43]);                 // Operating Class 81 (2.4 GHz).
    TEST_ASSERT_EQUAL_UINT8(kChannel, frame[44]);           // Channel = the target channel.
    TEST_ASSERT_EQUAL_UINT8(7, frame[45]);                  // PHY Type (HT).
}

// An undersized buffer is refused (0, nothing written), never a truncated frame (§3).
void test_undersized_buffer_refused(void) {
    uint8_t frame[kBtmFrameLen];
    std::memset(frame, 0xEE, sizeof(frame));
    const size_t n = buildBtmRequestFrame(frame, kBtmFrameLen - 1, kBssid, kCandidate, kChannel, kDialogToken);
    TEST_ASSERT_EQUAL_UINT(0, n);
    TEST_ASSERT_EQUAL_UINT8(0xEE, frame[0]);  // untouched — no partial write.
}

// A null pointer is refused (0), never dereferenced (§3).
void test_null_pointers_refused(void) {
    uint8_t frame[kBtmFrameLen];
    TEST_ASSERT_EQUAL_UINT(0, buildBtmRequestFrame(nullptr, kBtmFrameLen, kBssid, kCandidate, kChannel, 1));
    TEST_ASSERT_EQUAL_UINT(0, buildBtmRequestFrame(frame, sizeof(frame), nullptr, kCandidate, kChannel, 1));
    TEST_ASSERT_EQUAL_UINT(0, buildBtmRequestFrame(frame, sizeof(frame), kBssid, nullptr, kChannel, 1));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_btm_management_header);
    RUN_TEST(test_btm_wnm_body);
    RUN_TEST(test_disassoc_timer_little_endian);
    RUN_TEST(test_neighbor_report_ie);
    RUN_TEST(test_undersized_buffer_refused);
    RUN_TEST(test_null_pointers_refused);
    return UNITY_END();
}
