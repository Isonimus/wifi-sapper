/**
 * @file test_provisioning_store.cpp
 * @brief Native unit tests for the NVS store (ADR-0008) behind the fake <Preferences.h>.
 *
 * Proves the store's failure and stale-state behaviour that the hardware lane (Scenarios C, D)
 * cannot induce on demand: a partial write must never leave a mixed triad, and an invalid seed
 * must clear any credentials a prior flash left behind. Both are regressions for defects the
 * slice-0007 freeze adversarial pass found (ADR-0008).
 */
#include <unity.h>

#include <Preferences.h>  // the native fake: resetNvs(), failPutKey() (ADR-0008)

#include <cstring>

#include "net/provisioning_store.h"

using namespace sapper;

// The NVS key whose write we fault-inject. Must match the store's `wpasec_key` (the middle of the
// pass -> key -> ssid write order), so a failed middle write is what leaves a would-be mix.
static const char* const kMiddleWriteKey = "wpasec_key";

void setUp(void) { sapper_test::resetNvs(); }
void tearDown(void) { sapper_test::resetNvs(); }

static ProvisioningRecord makeRecord(const char* ssid, const char* pass, const char* key) {
    ProvisioningRecord record = {};
    std::snprintf(record.ssid, sizeof(record.ssid), "%s", ssid);
    std::snprintf(record.pass, sizeof(record.pass), "%s", pass);
    std::snprintf(record.key, sizeof(record.key), "%s", key);
    return record;
}

// --- persist / load round-trip ----------------------------------------------

void test_persist_then_load_roundtrips(void) {
    const ProvisioningRecord in = makeRecord("home-net", "correcthorse", "deadbeefkey");
    TEST_ASSERT_TRUE(persistProvisioning(in));

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_STRING("home-net", out.ssid);
    TEST_ASSERT_EQUAL_STRING("correcthorse", out.pass);
    TEST_ASSERT_EQUAL_STRING("deadbeefkey", out.key);
}

void test_load_on_first_boot_is_not_provisioned(void) {
    // Nothing ever written: the read-only begin fails and load reports "not provisioned".
    ProvisioningRecord out = {};
    TEST_ASSERT_FALSE(loadProvisioning(out));
}

// --- finding #1: a partial write must wipe, never leave a mix ----------------

void test_partial_write_on_reprovision_wipes_instead_of_mixing(void) {
    // A device already provisioned with a good triad.
    TEST_ASSERT_TRUE(persistProvisioning(makeRecord("net-old", "passOldAAAA", "keyOldAAAA")));

    // Re-provision to a new triad, but the middle write (wpasec_key) fails mid-way.
    sapper_test::failPutKey() = kMiddleWriteKey;
    TEST_ASSERT_FALSE(persistProvisioning(makeRecord("net-new", "passNewBBBB", "keyNewBBBB")));
    sapper_test::failPutKey().clear();

    // The store must NOT now hold (net-old, passNewBBBB, keyOldAAAA) — a triad no one submitted
    // that still validates. A partial failure leaves nothing usable, so the next boot re-opens the
    // portal rather than associating with a Frankenstein credential set (ADR-0008).
    ProvisioningRecord out = {};
    TEST_ASSERT_FALSE(loadProvisioning(out));
}

// --- finding #2: an invalid seed clears stale credentials --------------------

void test_seed_invalid_clears_stale_triad(void) {
    // A real triad from a prior flash.
    TEST_ASSERT_TRUE(persistProvisioning(makeRecord("net-old", "passOldAAAA", "keyOldAAAA")));

    // A hooks build with no credential flags seeds an empty (invalid) triad.
    seedProvisioning(ProvisioningRecord{});

    // The store must reflect the (empty) seed, not inherit the stale creds: load reports "not
    // provisioned" so the boot gate routes to the portal (ADR-0008, fail loud).
    ProvisioningRecord out = {};
    TEST_ASSERT_FALSE(loadProvisioning(out));
}

void test_seed_valid_replaces_triad(void) {
    TEST_ASSERT_TRUE(persistProvisioning(makeRecord("net-old", "passOldAAAA", "keyOldAAAA")));

    seedProvisioning(makeRecord("net-seed", "passSeedCCC", "keySeedCCC"));

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_STRING("net-seed", out.ssid);
    TEST_ASSERT_EQUAL_STRING("passSeedCCC", out.pass);
    TEST_ASSERT_EQUAL_STRING("keySeedCCC", out.key);
}

// --- slice-0030: the deauth arm flag round-trips, and defaults OFF (ADR-0029) ------------------

void test_deauth_arm_roundtrips_and_defaults_off(void) {
    // A default record (makeRecord zeroes the struct) is disarmed, and stays disarmed across a
    // round-trip — arming is never a side effect of provisioning credentials.
    ProvisioningRecord disarmed = makeRecord("net-a", "passAAAAAAAA", "keyAAAAAAAA");
    TEST_ASSERT_FALSE(disarmed.deauthEnabled);
    TEST_ASSERT_TRUE(persistProvisioning(disarmed));
    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.deauthEnabled);

    // Explicitly armed: the flag persists and loads back armed.
    ProvisioningRecord armed = makeRecord("net-b", "passBBBBBBBB", "keyBBBBBBBB");
    armed.deauthEnabled = true;
    TEST_ASSERT_TRUE(persistProvisioning(armed));
    ProvisioningRecord out2 = {};
    TEST_ASSERT_TRUE(loadProvisioning(out2));
    TEST_ASSERT_TRUE(out2.deauthEnabled);
}

void test_deauth_absent_key_loads_disarmed(void) {
    // A device provisioned before the arm flag existed: a valid triad in NVS but no deauth key. The
    // NVS names are the store's wire format (provisioning_store.cpp), seeded raw here to reproduce the
    // upgrade. loadProvisioning must read the missing key as false — an upgrade never silently arms.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.deauthEnabled);
}

// --- slice-0113: the PMKID-solicit arm flag round-trips, and defaults OFF (ADR-0110 #5d) -------

void test_pmkid_solicit_arm_roundtrips_and_defaults_off(void) {
    // A default record is un-armed and stays so across a round-trip — soliciting (which impersonates a
    // station) is never a side effect of provisioning credentials, exactly like the deauth arm.
    ProvisioningRecord disarmed = makeRecord("net-a", "passAAAAAAAA", "keyAAAAAAAA");
    TEST_ASSERT_FALSE(disarmed.pmkidSolicit);
    TEST_ASSERT_TRUE(persistProvisioning(disarmed));
    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.pmkidSolicit);

    // Explicitly armed: the flag persists and loads back armed, independent of the deauth arm (left off).
    ProvisioningRecord armed = makeRecord("net-b", "passBBBBBBBB", "keyBBBBBBBB");
    armed.pmkidSolicit = true;
    TEST_ASSERT_TRUE(persistProvisioning(armed));
    ProvisioningRecord out2 = {};
    TEST_ASSERT_TRUE(loadProvisioning(out2));
    TEST_ASSERT_TRUE(out2.pmkidSolicit);
    TEST_ASSERT_FALSE(out2.deauthEnabled);  // the two arms are independent
}

void test_pmkid_solicit_absent_key_loads_disarmed(void) {
    // A device provisioned before the solicit arm existed: a valid triad in NVS but no pmkid_arm key.
    // loadProvisioning must read the missing key as false — an upgrade never silently arms solicitation.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.pmkidSolicit);
}

void test_qosnull_stim_arm_roundtrips_and_defaults_off(void) {
    // A default record is un-armed and stays so across a round-trip — QoS-Null stimulation (which spoofs a
    // client's MAC) is never a side effect of provisioning credentials, like the other two arms (ADR-0132).
    ProvisioningRecord disarmed = makeRecord("net-a", "passAAAAAAAA", "keyAAAAAAAA");
    TEST_ASSERT_FALSE(disarmed.qosNullStim);
    TEST_ASSERT_TRUE(persistProvisioning(disarmed));
    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.qosNullStim);

    // Explicitly armed: the flag persists and loads back armed, independent of the other two arms (off).
    ProvisioningRecord armed = makeRecord("net-b", "passBBBBBBBB", "keyBBBBBBBB");
    armed.qosNullStim = true;
    TEST_ASSERT_TRUE(persistProvisioning(armed));
    ProvisioningRecord out2 = {};
    TEST_ASSERT_TRUE(loadProvisioning(out2));
    TEST_ASSERT_TRUE(out2.qosNullStim);
    TEST_ASSERT_FALSE(out2.deauthEnabled);
    TEST_ASSERT_FALSE(out2.pmkidSolicit);
}

void test_qosnull_stim_absent_key_loads_disarmed(void) {
    // A device provisioned before the QoS-Null arm existed: a valid triad in NVS but no qosnull_arm key.
    // loadProvisioning must read the missing key as false — an upgrade never silently arms stimulation.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.qosNullStim);
}

void test_btm_steer_arm_roundtrips_and_defaults_off(void) {
    // A default record is un-armed and stays so across a round-trip — BTM steering (which impersonates an AP
    // steering its clients) is never a side effect of provisioning credentials, like the other three arms
    // (ADR-0134).
    ProvisioningRecord disarmed = makeRecord("net-a", "passAAAAAAAA", "keyAAAAAAAA");
    TEST_ASSERT_FALSE(disarmed.btmSteer);
    TEST_ASSERT_TRUE(persistProvisioning(disarmed));
    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.btmSteer);

    // Explicitly armed: the flag persists and loads back armed, independent of the other three arms (off).
    ProvisioningRecord armed = makeRecord("net-b", "passBBBBBBBB", "keyBBBBBBBB");
    armed.btmSteer = true;
    TEST_ASSERT_TRUE(persistProvisioning(armed));
    ProvisioningRecord out2 = {};
    TEST_ASSERT_TRUE(loadProvisioning(out2));
    TEST_ASSERT_TRUE(out2.btmSteer);
    TEST_ASSERT_FALSE(out2.deauthEnabled);
    TEST_ASSERT_FALSE(out2.pmkidSolicit);
    TEST_ASSERT_FALSE(out2.qosNullStim);
}

void test_btm_steer_absent_key_loads_disarmed(void) {
    // A device provisioned before the BTM arm existed: a valid triad in NVS but no btm_arm key.
    // loadProvisioning must read the missing key as false — an upgrade never silently arms steering.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_FALSE(out.btmSteer);
}

// --- slice-0036: the per-type push selector round-trips, with migration defaults (ADR-0035) ---------

void test_notify_selector_roundtrips(void) {
    // Explicitly set all three, with cracked OFF *despite* its true default: persist writes each key, so
    // load reads the stored value back — an explicit false must not be overridden by the migration default.
    ProvisioningRecord in = makeRecord("net-n", "passNNNNNNNN", "keyNNNNNNNN");
    in.notifyCaptured = true;
    in.notifyCracked = false;
    in.notifySyncError = true;
    TEST_ASSERT_TRUE(persistProvisioning(in));

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_TRUE(out.notifyCaptured);
    TEST_ASSERT_FALSE(out.notifyCracked);
    TEST_ASSERT_TRUE(out.notifySyncError);
}

void test_notify_absent_keys_load_with_migration_defaults(void) {
    // A device provisioned before the selector existed: a valid triad in NVS, no notify keys. Seeded raw
    // (the store's wire names) to reproduce the upgrade. loadProvisioning must apply the
    // behaviour-preserving defaults (ADR-0035 decision 5): cracked ON (keeps the ADR-0023 push),
    // captured/sync-error OFF (opt-in, no surprise flood on upgrade). Guards the getBool(key, default)
    // arguments — a swapped default here re-introduces exactly that regression.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_TRUE(out.notifyCracked);
    TEST_ASSERT_FALSE(out.notifyCaptured);
    TEST_ASSERT_FALSE(out.notifySyncError);
}

// --- slice-0040: the Maintenance AP passphrase round-trips, absent = empty fallback (ADR-0039) ------

void test_maintenance_pass_roundtrips(void) {
    ProvisioningRecord in = makeRecord("net-m", "passMMMMMMMM", "keyMMMMMMMM");
    std::snprintf(in.maintenancePass, sizeof(in.maintenancePass), "dashboardpw1");
    TEST_ASSERT_TRUE(persistProvisioning(in));

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_STRING("dashboardpw1", out.maintenancePass);
}

void test_maintenance_pass_defaults_empty_for_a_preexisting_record(void) {
    // A device provisioned before the field existed: a valid triad in NVS, no maint_pass key. Seeded raw
    // (the store's wire names) to reproduce the upgrade. loadProvisioning must read it back empty — the
    // behaviour-preserving default, so the Maintenance AP keeps using kSoftApPassword, unchanged.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_STRING("", out.maintenancePass);
}

// --- slice-0094: the screen-dim delays round-trip, absent = 0 (off) (ADR-0093) ----------------------

void test_screen_dim_delays_roundtrip(void) {
    ProvisioningRecord in = makeRecord("net-d", "passDDDDDDDD", "keyDDDDDDDD");
    in.screenDimAfterSec = 20;
    in.screenOffAfterSec = 60;
    TEST_ASSERT_TRUE(persistProvisioning(in));

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_UINT16(20, out.screenDimAfterSec);
    TEST_ASSERT_EQUAL_UINT16(60, out.screenOffAfterSec);
}

void test_screen_dim_delays_default_zero_for_a_preexisting_record(void) {
    // A device provisioned before the fields existed: a valid triad, no dim_after/off_after keys. Must
    // read back 0 (feature off), the behaviour-preserving default so dimming stays off until opted in.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_UINT16(0, out.screenDimAfterSec);
    TEST_ASSERT_EQUAL_UINT16(0, out.screenOffAfterSec);
}

// --- ADR-0109 slice 5: the pwncrack key round-trips, absent = empty (pwncrack off) ------------------

void test_pwncrack_key_roundtrips(void) {
    ProvisioningRecord in = makeRecord("net-p", "passPPPPPPPP", "keyPPPPPPPP");
    std::snprintf(in.pwncrackKey, sizeof(in.pwncrackKey), "pwncrack-secret-token");
    TEST_ASSERT_TRUE(persistProvisioning(in));

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_STRING("pwncrack-secret-token", out.pwncrackKey);
}

void test_pwncrack_key_defaults_empty_for_a_preexisting_record(void) {
    // A device provisioned before the field existed: a valid triad in NVS, no pwncrack_key key. Seeded raw
    // (the store's wire names) to reproduce the upgrade. loadProvisioning must read it back empty — the
    // behaviour-preserving default, so the pwncrack second backend stays unwired and a wpa-sec-only device
    // is byte-for-byte unchanged (ADR-0109 #46, the optional-key boundary). The record still loads usable,
    // which also proves the empty pwncrack key does not gate the wpa-sec association triad.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin("sapper", /*readOnly=*/false));
    prefs.putString("wifi_ssid", "legacy-net");
    prefs.putString("wifi_pass", "legacypass1");
    prefs.putString("wpasec_key", "legacykey01");
    prefs.end();

    ProvisioningRecord out = {};
    TEST_ASSERT_TRUE(loadProvisioning(out));
    TEST_ASSERT_EQUAL_STRING("", out.pwncrackKey);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_persist_then_load_roundtrips);
    RUN_TEST(test_load_on_first_boot_is_not_provisioned);
    RUN_TEST(test_partial_write_on_reprovision_wipes_instead_of_mixing);
    RUN_TEST(test_seed_invalid_clears_stale_triad);
    RUN_TEST(test_seed_valid_replaces_triad);
    RUN_TEST(test_deauth_arm_roundtrips_and_defaults_off);
    RUN_TEST(test_deauth_absent_key_loads_disarmed);
    RUN_TEST(test_pmkid_solicit_arm_roundtrips_and_defaults_off);
    RUN_TEST(test_pmkid_solicit_absent_key_loads_disarmed);
    RUN_TEST(test_qosnull_stim_arm_roundtrips_and_defaults_off);
    RUN_TEST(test_qosnull_stim_absent_key_loads_disarmed);
    RUN_TEST(test_btm_steer_arm_roundtrips_and_defaults_off);
    RUN_TEST(test_btm_steer_absent_key_loads_disarmed);
    RUN_TEST(test_notify_selector_roundtrips);
    RUN_TEST(test_notify_absent_keys_load_with_migration_defaults);
    RUN_TEST(test_maintenance_pass_roundtrips);
    RUN_TEST(test_maintenance_pass_defaults_empty_for_a_preexisting_record);
    RUN_TEST(test_screen_dim_delays_roundtrip);
    RUN_TEST(test_screen_dim_delays_default_zero_for_a_preexisting_record);
    RUN_TEST(test_pwncrack_key_roundtrips);
    RUN_TEST(test_pwncrack_key_defaults_empty_for_a_preexisting_record);
    return UNITY_END();
}
