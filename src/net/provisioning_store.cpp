/**
 * @file provisioning_store.cpp
 * @brief NVS-backed provisioning store over Arduino `Preferences` (ADR-0006). Device-only.
 */
#include "net/provisioning_store.h"

#include <Preferences.h>

#include <cstring>

namespace sapper {
namespace {

// The one NVS namespace and key set for provisioned secrets. File-local so the single-writer
// seam (CLAUDE.md §4 invariant #6) is a grep away: these names appear in this file and nowhere
// else. NVS caps namespace and key names at 15 chars — all four are within it.
constexpr char kNamespace[] = "sapper";
constexpr char kKeySsid[] = "wifi_ssid";
constexpr char kKeyPass[] = "wifi_pass";
constexpr char kKeyKey[] = "wpasec_key";
constexpr char kKeyWebhook[] = "webhook_url";  // 11 chars, within NVS's 15-char key limit.
constexpr char kKeyDeauth[] = "deauth_arm";    // 10 chars; the default-off deauth arm flag (ADR-0029).
constexpr char kKeyPmkid[] = "pmkid_arm";      // 9 chars; the default-off PMKID-solicit arm flag (ADR-0110).
constexpr char kKeyQosNull[] = "qosnull_arm";  // 11 chars; the default-off QoS-Null stim arm flag (ADR-0132).
constexpr char kKeyBtm[] = "btm_arm";          // 7 chars; the default-off BTM-steering arm flag (ADR-0134).
// Per-type push selector (ADR-0035, §4 #19); each within NVS's 15-char key limit. notify_crk defaults
// TRUE on read to preserve the pre-0035 crack push; the other two default FALSE (opt-in, high-volume).
constexpr char kKeyNotifyCap[] = "notify_cap";
constexpr char kKeyNotifyCrk[] = "notify_crk";
constexpr char kKeyNotifyErr[] = "notify_err";
constexpr char kKeyMaintPass[] = "maint_pass";  // 10 chars; the optional Maintenance AP passphrase (ADR-0039).
constexpr char kKeyDimAfter[] = "dim_after";    // 9 chars; inactivity screen-dim delay in seconds (ADR-0093).
constexpr char kKeyOffAfter[] = "off_after";    // 9 chars; inactivity screen-off delay in seconds (ADR-0093).
constexpr char kKeyPwncrack[] = "pwncrack_key";  // 12 chars; the optional pwncrack second-backend key (ADR-0109).

}  // namespace

bool loadProvisioning(ProvisioningRecord& out) {
    // Zero first: on any early return the caller reads a clean record, never a stale stack buffer.
    std::memset(&out, 0, sizeof(out));

    Preferences prefs;
    // Read-only begin returns false when the namespace was never created — i.e. first boot,
    // which is "not provisioned", not an error.
    if (!prefs.begin(kNamespace, /*readOnly=*/true)) {
        return false;
    }
    prefs.getString(kKeySsid, out.ssid, sizeof(out.ssid));
    prefs.getString(kKeyPass, out.pass, sizeof(out.pass));
    prefs.getString(kKeyKey, out.key, sizeof(out.key));
    // Optional (ADR-0023): absent on a device provisioned before webhooks existed, which getString
    // leaves as the zeroed default — an empty URL means "push disabled", not a load failure, so it
    // never affects the validity gate below.
    prefs.getString(kKeyWebhook, out.webhookUrl, sizeof(out.webhookUrl));
    // Default-off (ADR-0029): a device provisioned before this flag existed, or one whose operator
    // left the box unchecked, reads back disarmed — arming is never silent. Not part of the validity
    // gate below (deauth is optional, like the webhook).
    out.deauthEnabled = prefs.getBool(kKeyDeauth, /*defaultValue=*/false);
    // Default-off (ADR-0110 #5d): the second active-TX arm. A device provisioned before it existed,
    // or one whose operator left the box unchecked, reads back un-armed — solicitation (which
    // impersonates a station) is never silent. Independent of the deauth arm; not part of the gate.
    out.pmkidSolicit = prefs.getBool(kKeyPmkid, /*defaultValue=*/false);
    // Default-off (ADR-0132): the third active-TX arm. A device provisioned before it existed, or one
    // whose operator left the box unchecked, reads back un-armed — QoS-Null (which spoofs an observed
    // client's MAC) is never silent. Independent of the other two arms; not part of the validity gate.
    out.qosNullStim = prefs.getBool(kKeyQosNull, /*defaultValue=*/false);
    // Default-off (ADR-0134): the fourth active-TX arm. A device provisioned before it existed, or one
    // whose operator left the box unchecked, reads back un-armed — BTM steering (which impersonates an AP
    // steering its clients) is never silent. Independent of the other three arms; not part of the gate.
    out.btmSteer = prefs.getBool(kKeyBtm, /*defaultValue=*/false);
    // Per-type push selector (ADR-0035 decision 5). notifyCracked defaults TRUE so a device provisioned
    // before this slice keeps its ADR-0023 crack push; the two new, high-volume types default FALSE so an
    // upgrade never starts a surprise flood. Optional, like the webhook — not part of the validity gate.
    out.notifyCaptured = prefs.getBool(kKeyNotifyCap, /*defaultValue=*/false);
    out.notifyCracked = prefs.getBool(kKeyNotifyCrk, /*defaultValue=*/true);
    out.notifySyncError = prefs.getBool(kKeyNotifyErr, /*defaultValue=*/false);
    // Optional Maintenance AP passphrase (ADR-0039): absent on a device provisioned before it existed,
    // which getString leaves empty — the behaviour-preserving default is the published kSoftApPassword
    // fallback the AP already used, so an upgrade never changes the Maintenance AP secret silently.
    prefs.getString(kKeyMaintPass, out.maintenancePass, sizeof(out.maintenancePass));
    // Inactivity screen-dim delays (ADR-0093): absent on a device provisioned before they existed, where
    // getUShort reads back 0 (feature off) — the behaviour-preserving default, so dimming stays off until
    // the operator opts in. Optional, not part of the validity gate below.
    out.screenDimAfterSec = prefs.getUShort(kKeyDimAfter, /*defaultValue=*/0);
    out.screenOffAfterSec = prefs.getUShort(kKeyOffAfter, /*defaultValue=*/0);
    // Optional pwncrack key (ADR-0109 #46): absent on a device provisioned before it existed, which
    // getString leaves empty — the behaviour-preserving default (the pwncrack backend stays unwired, so a
    // wpa-sec-only device is byte-for-byte unchanged). Validated separately, never in the gate below.
    prefs.getString(kKeyPwncrack, out.pwncrackKey, sizeof(out.pwncrackKey));
    prefs.end();

    // A half-written or corrupt triad reads as "not provisioned" so the boot gate opens the
    // portal rather than trying to associate with junk (fail loud, no masking fallback).
    return validateCredentials(out.ssid, out.pass, out.key) == CredentialError::None;
}

bool persistProvisioning(const ProvisioningRecord& record) {
    // Validate before opening NVS: an invalid triad must never overwrite a good stored record.
    if (validateCredentials(record.ssid, record.pass, record.key) != CredentialError::None) {
        return false;
    }

    Preferences prefs;
    if (!prefs.begin(kNamespace, /*readOnly=*/false)) {
        return false;  // NVS unavailable — fail loud; do not report a store that did not happen.
    }

    // Each putString returns the bytes stored; a short count is a failed write (0 is valid only
    // for the open-network empty passphrase, where strlen is also 0). All three are attempted
    // unconditionally rather than short-circuited: a short-circuit would skip the SSID write after
    // an earlier failure and, on a *re-provision*, leave the previous SSID and key sitting beside
    // the newly written pass — a mixed triad that still passes validateCredentials() and loads as
    // usable, associating with wrong credentials. On any failed write we clear the namespace, so
    // the store holds a complete triad or nothing — never a mix (provisioning_store.h) — and the
    // next boot falls back to the portal instead of a half-updated credential set.
    const bool wrotePass = prefs.putString(kKeyPass, record.pass) == std::strlen(record.pass);
    const bool wroteKey = prefs.putString(kKeyKey, record.key) == std::strlen(record.key);
    const bool wroteSsid = prefs.putString(kKeySsid, record.ssid) == std::strlen(record.ssid);
    // The webhook URL is optional (ADR-0023): an empty value stores 0 bytes, which equals its strlen,
    // so it counts as written and an unconfigured push does not fail the persist. It rides the same
    // all-or-nothing clear() below, so a partial write never leaves a webhook beside a stale triad.
    const bool wroteWebhook =
        prefs.putString(kKeyWebhook, record.webhookUrl) == std::strlen(record.webhookUrl);
    // The arm flag (ADR-0029): putBool stores one byte and returns 1 on success. It rides the same
    // all-or-nothing clear() below, so a partial write never leaves a stale arm state beside a fresh
    // triad — a re-provision that fails mid-way disarms rather than silently keeping deauth on.
    const bool wroteDeauth = prefs.putBool(kKeyDeauth, record.deauthEnabled) == sizeof(uint8_t);
    // The PMKID-solicit arm (ADR-0110 #5d): one byte, riding the same all-or-nothing clear() below so
    // a partial write never leaves a stale arm state beside a fresh triad (the deauth-arm shape).
    const bool wrotePmkid = prefs.putBool(kKeyPmkid, record.pmkidSolicit) == sizeof(uint8_t);
    // The QoS-Null stim arm (ADR-0132): one byte, riding the same all-or-nothing clear() below so a
    // partial write never leaves a stale arm state beside a fresh triad (the deauth-arm shape).
    const bool wroteQosNull = prefs.putBool(kKeyQosNull, record.qosNullStim) == sizeof(uint8_t);
    // The BTM-steering arm (ADR-0134): one byte, riding the same all-or-nothing clear() below so a partial
    // write never leaves a stale arm state beside a fresh triad (the deauth-arm shape).
    const bool wroteBtm = prefs.putBool(kKeyBtm, record.btmSteer) == sizeof(uint8_t);
    // The per-type push selector (ADR-0035): three one-byte flags, riding the same all-or-nothing clear()
    // below so a partial write never leaves a stale selector beside a fresh triad.
    const bool wroteNotifyCap = prefs.putBool(kKeyNotifyCap, record.notifyCaptured) == sizeof(uint8_t);
    const bool wroteNotifyCrk = prefs.putBool(kKeyNotifyCrk, record.notifyCracked) == sizeof(uint8_t);
    const bool wroteNotifyErr = prefs.putBool(kKeyNotifyErr, record.notifySyncError) == sizeof(uint8_t);
    // The Maintenance AP passphrase (ADR-0039): optional, so an empty value stores 0 bytes == its strlen
    // and counts as written. It rides the same all-or-nothing clear() below, so a partial write never
    // leaves a stale passphrase beside a fresh triad.
    const bool wroteMaintPass =
        prefs.putString(kKeyMaintPass, record.maintenancePass) == std::strlen(record.maintenancePass);
    // The screen-dim delays (ADR-0093): two u16 values, riding the same all-or-nothing clear() below so a
    // partial write never leaves a stale delay beside a fresh triad.
    const bool wroteDimAfter = prefs.putUShort(kKeyDimAfter, record.screenDimAfterSec) == sizeof(uint16_t);
    const bool wroteOffAfter = prefs.putUShort(kKeyOffAfter, record.screenOffAfterSec) == sizeof(uint16_t);
    // The pwncrack key (ADR-0109 #46): optional, so an empty value stores 0 bytes == its strlen and counts
    // as written. It rides the same all-or-nothing clear() below, so a partial write never leaves a stale
    // pwncrack key beside a fresh triad.
    const bool wrotePwncrack =
        prefs.putString(kKeyPwncrack, record.pwncrackKey) == std::strlen(record.pwncrackKey);
    const bool wrote = wrotePass && wroteKey && wroteSsid && wroteWebhook && wroteDeauth &&
                       wrotePmkid && wroteQosNull && wroteBtm && wroteNotifyCap && wroteNotifyCrk && wroteNotifyErr &&
                       wroteMaintPass && wroteDimAfter && wroteOffAfter && wrotePwncrack;
    if (!wrote) {
        prefs.clear();  // partial write — wipe so no mixed triad can survive to the next boot.
    }
    prefs.end();
    return wrote;
}

void clearProvisioning() {
    Preferences prefs;
    if (!prefs.begin(kNamespace, /*readOnly=*/false)) {
        return;  // namespace absent or NVS down — nothing to clear.
    }
    prefs.clear();  // wipe every key in the namespace, forcing the next boot into the portal.
    prefs.end();
}

void seedProvisioning(const ProvisioningRecord& seed) {
    // Persist a valid seed; on an invalid one (e.g. a hooks build with no credential flags) clear
    // any stored triad so the store reflects exactly this seed rather than a prior flash's creds.
    if (!persistProvisioning(seed)) {
        clearProvisioning();
    }
}

}  // namespace sapper
