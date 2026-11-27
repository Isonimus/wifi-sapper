/**
 * @file test_qos_null.cpp
 * @brief Native unit tests for the pure QoS Null-Data frame builder (slice-0133, ADR-0132).
 *
 * Proves the exact 26-byte 802.11 QoS Null-Data layout, the PWR_MGT bit toggle, the client-to-AP
 * addressing (RA=BSSID, TA=client, A3=BSSID, ToDS=1/FromDS=0), the 12-bit little-endian sequence
 * encoding, and fail-closed on a null pointer / undersized buffer — the whole proof for this pure
 * layer, no radio (project CLAUDE.md §3). A reordered field or a wrong FC byte silently stops the
 * stimulation working on hardware, so the byte layout is the load-bearing artifact.
 */
#include <unity.h>

#include <cstring>

#include "net/qos_null.h"

using namespace sapper;

static const uint8_t kBssid[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t kClient[6] = {0x06, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};

void setUp(void) {}
void tearDown(void) {}

// The QoS Null-Data frame has the exact 26-byte 802.11 layout, PWR_MGT clear.
void test_qos_null_byte_layout_pwr_clear(void) {
    uint8_t frame[kQosNullFrameLen];
    const size_t n = buildQosNullFrame(frame, sizeof(frame), kBssid, kClient, /*pwrMgt=*/false, 0);
    TEST_ASSERT_EQUAL_UINT(kQosNullFrameLen, n);

    TEST_ASSERT_EQUAL_UINT8(0xC8, frame[0]);  // FC0: version 0, data type, QoS-Null subtype.
    TEST_ASSERT_EQUAL_UINT8(0x01, frame[1]);  // FC1: ToDS=1, FromDS=0, PWR_MGT clear.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[2]);  // duration.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[3]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kBssid, &frame[4], 6);    // Addr1 (RA) = BSSID.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kClient, &frame[10], 6);  // Addr2 (TA) = spoofed client.
    TEST_ASSERT_EQUAL_UINT8_ARRAY(kBssid, &frame[16], 6);   // Addr3 (DA) = BSSID.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[22]);  // sequence control low (seq 0, frag 0).
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[23]);  // sequence control high.
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[24]);  // QoS Control low (TID 0).
    TEST_ASSERT_EQUAL_UINT8(0x00, frame[25]);  // QoS Control high.
}

// The PWR_MGT bit is bit 4 of frame-control byte 1, set only when requested.
void test_pwr_mgt_bit_set(void) {
    uint8_t frame[kQosNullFrameLen];
    buildQosNullFrame(frame, sizeof(frame), kBssid, kClient, /*pwrMgt=*/true, 0);
    TEST_ASSERT_EQUAL_UINT8(0x11, frame[1]);  // ToDS=1 (0x01) | PWR_MGT (0x10).
    // Only bit 4 differs between the set and clear forms; no other byte moves.
    uint8_t clear[kQosNullFrameLen];
    buildQosNullFrame(clear, sizeof(clear), kBssid, kClient, /*pwrMgt=*/false, 0);
    TEST_ASSERT_EQUAL_UINT8(frame[1] & ~0x10, clear[1]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(&clear[2], &frame[2], kQosNullFrameLen - 2);  // bytes 2..25 identical.
}

// The 802.11 sequence number occupies the top 12 bits; the low 4 (fragment) stay 0, little-endian.
void test_sequence_number_encoding(void) {
    uint8_t frame[kQosNullFrameLen];
    // seq 0x123 -> seqCtrl = 0x123 << 4 = 0x1230, little-endian bytes 0x30, 0x12.
    buildQosNullFrame(frame, sizeof(frame), kBssid, kClient, false, 0x123);
    TEST_ASSERT_EQUAL_UINT8(0x30, frame[22]);
    TEST_ASSERT_EQUAL_UINT8(0x12, frame[23]);
}

// A sequence number above 12 bits is masked, never spilling into the fragment nibble or beyond.
void test_sequence_number_masked_to_12_bits(void) {
    uint8_t frame[kQosNullFrameLen];
    // 0xFABC & 0x0FFF = 0x0ABC, << 4 = 0xABC0, little-endian 0xC0, 0xAB.
    buildQosNullFrame(frame, sizeof(frame), kBssid, kClient, false, 0xFABC);
    TEST_ASSERT_EQUAL_UINT8(0xC0, frame[22]);
    TEST_ASSERT_EQUAL_UINT8(0xAB, frame[23]);
}

// An undersized buffer is refused (0, nothing written), never a truncated frame (§3).
void test_undersized_buffer_refused(void) {
    uint8_t frame[kQosNullFrameLen];
    std::memset(frame, 0xEE, sizeof(frame));
    const size_t n = buildQosNullFrame(frame, kQosNullFrameLen - 1, kBssid, kClient, true, 7);
    TEST_ASSERT_EQUAL_UINT(0, n);
    TEST_ASSERT_EQUAL_UINT8(0xEE, frame[0]);  // untouched — no partial write.
}

// A null pointer is refused (0), never dereferenced (§3).
void test_null_pointers_refused(void) {
    uint8_t frame[kQosNullFrameLen];
    TEST_ASSERT_EQUAL_UINT(0, buildQosNullFrame(nullptr, kQosNullFrameLen, kBssid, kClient, true, 0));
    TEST_ASSERT_EQUAL_UINT(0, buildQosNullFrame(frame, sizeof(frame), nullptr, kClient, true, 0));
    TEST_ASSERT_EQUAL_UINT(0, buildQosNullFrame(frame, sizeof(frame), kBssid, nullptr, true, 0));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_qos_null_byte_layout_pwr_clear);
    RUN_TEST(test_pwr_mgt_bit_set);
    RUN_TEST(test_sequence_number_encoding);
    RUN_TEST(test_sequence_number_masked_to_12_bits);
    RUN_TEST(test_undersized_buffer_refused);
    RUN_TEST(test_null_pointers_refused);
    return UNITY_END();
}
