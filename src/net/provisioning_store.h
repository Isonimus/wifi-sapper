/**
 * @file provisioning_store.h
 * @brief The NVS seam for provisioned secrets (ADR-0006, CLAUDE.md §4 invariant #6).
 *
 * Device-only: wraps Arduino `Preferences` (NVS), so it is excluded from the native lane and
 * proven on hardware by the slice-0007 verify script (Scenarios C, D). The pure validation and
 * boot-gate logic these functions rest on live in provisioning.h and are host-tested (lane 1).
 *
 * Single writer, one reader path (invariant #6): `persistProvisioning()` is the *only* function
 * that writes credentials, `loadProvisioning()` the only one that reads them, `clearProvisioning()`
 * the only one that erases them. No call site touches the `sapper` NVS namespace directly, so a
 * grep for the namespace name finds exactly this file — that is what makes the invariant checkable.
 *
 * Provisioning is deliberately NOT reachable from the serial vocabulary (invariant #7): nothing
 * here is wired to a serial command. Under `SAPPER_TEST_HOOKS` the bench harness seeds a record
 * through `persistProvisioning()` at boot via compile-time build flags — a build-time path, never
 * a runtime serial actuation.
 */
#pragma once

#include "net/provisioning.h"

namespace sapper {

/**
 * @brief A credential triad as stored in NVS. NUL-terminated C strings, one over each protocol
 *        maximum so a value at the bound still terminates. Plain aggregate — no secrets logic.
 */
struct ProvisioningRecord {
    char ssid[kMaxSsidLen + 1];
    char pass[kMaxPassLen + 1];
    char key[kMaxKeyLen + 1];
    /// Optional push-notification endpoint (ADR-0023). Empty when push is not configured; validated
    /// separately by isUsableWebhookUrl(), so a bad value disables push without gating the boot triad.
    char webhookUrl[kMaxWebhookUrlLen + 1];
    /// Whether the operator has *armed* autonomous deauth (ADR-0029). Default **false**: the raw-TX
    /// capability ships in every binary, but the hunt loop transmits deauth only when this is set, so
    /// a fresh, upgraded, or unarmed device never jams. Set from the captive-portal checkbox; absent
    /// from NVS on a device provisioned before it existed, where getBool() reads it back as false.
    bool deauthEnabled;
    /// Whether the operator has *armed* clientless PMKID solicitation (ADR-0110 #5d). Default
    /// **false**, the second of the two decoupled active-TX arms (§4 #16 refined): the raw-TX path
    /// ships in every binary, but the hunt loop injects it and sets this arm only when the box is
    /// checked, so a fresh, upgraded, or unarmed device never impersonates a station. Independent of
    /// `deauthEnabled` — the four combinations give passive / Deauth / PMKID / Both. Set from the
    /// captive-portal checkbox; absent from NVS on a device provisioned before it existed, where
    /// getBool() reads it back as false (never silent arming). Optional, like the deauth arm: never
    /// part of the credential validity gate.
    bool pmkidSolicit;
    /// Whether the operator has *armed* QoS-Null quiet-client stimulation (ADR-0132). Default **false**,
    /// the third decoupled active-TX arm (§4 #16 refined to three flags): the raw-TX path ships in every
    /// binary, but the hunt loop sets this arm only when the box is checked, so a fresh, upgraded, or
    /// unarmed device never spoofs a client's MAC. Independent of `deauthEnabled`/`pmkidSolicit`. Set from
    /// the captive-portal checkbox; absent from NVS on a device provisioned before it existed, where
    /// getBool() reads it back as false (never silent arming). Optional, like the other two arms: never
    /// part of the credential validity gate.
    bool qosNullStim;
    /// Whether the operator has *armed* 802.11v BTM steering (ADR-0134). Default **false**, the fourth
    /// decoupled active-TX arm (§4 #16 refined to four flags): the raw-TX path ships in every binary, but
    /// the hunt loop sets this arm only when the box is checked, so a fresh, upgraded, or unarmed device
    /// never injects a BSS Transition Management Request. Independent of the other three arms. Set from the
    /// captive-portal checkbox; absent from NVS on a device provisioned before it existed, where getBool()
    /// reads it back as false (never silent arming). Optional, like the other three arms: never part of the
    /// credential validity gate. Experimental (whether a spoofed BTM survives PMF is unproven); the on-air
    /// question is carried in the LEDGER, not claimed here.
    bool btmSteer;
    /// Per-type off-device push selector (ADR-0035, §4 #19). Each gates whether that notification kind
    /// reaches the webhook; the local LED/screen/serial surfaces render every fact regardless. Set from
    /// the captive-portal checkboxes and read back with behaviour-preserving defaults for a device
    /// provisioned before they existed: notifyCracked absent → **true** (preserves the ADR-0023 crack
    /// push), the two new ones absent → **false** (opt-in; captures/sync-errors are high-volume, never a
    /// surprise flood after an upgrade). Moot unless webhookUrl is also set.
    bool notifyCaptured;
    bool notifyCracked;
    bool notifySyncError;
    /// Optional Maintenance SoftAP passphrase (ADR-0039 decision 6). Empty → the Maintenance AP falls
    /// back to the published kSoftApPassword; a non-empty value (WPA2 length, validated by
    /// isUsableMaintenancePass) hardens it so only the operator who set it can join and read the
    /// plaintext PSKs the dashboard serves. It is a *secret* like `key`/`pass`: never rendered back into
    /// served HTML (the setup form accepts-but-never-echoes it, §4 #20). Absent from NVS on a device
    /// provisioned before it existed, where getString leaves it empty (the behaviour-preserving default:
    /// the AP keeps using kSoftApPassword, exactly as it did before this field). Sized to the WPA2 max.
    char maintenancePass[kMaxPassLen + 1];
    /// Inactivity screen-dimming delays in seconds (ADR-0093, §4). 0 = feature off, the default and the
    /// behaviour-preserving value for a device provisioned before these existed (getUShort reads absent
    /// keys back as 0). `screenOffAfterSec`, when nonzero, is kept >= `screenDimAfterSec` at save so the
    /// readable dim stage is never skipped (the pure predicate is safe even if that clamp is bypassed).
    /// Optional, like the webhook/deauth fields: never part of the credential validity gate.
    uint16_t screenDimAfterSec;
    uint16_t screenOffAfterSec;
    /// Optional pwncrack.org API key (ADR-0109 #46). Empty → the pwncrack second backend stays unwired
    /// (the hunt loop attaches its uploader and cracked-source only when this is non-empty), so a
    /// wpa-sec-only device is byte-for-byte unchanged, like the optional webhook (ADR-0023). It is a
    /// *secret* like `key`/`maintenancePass`: never rendered back into served HTML (the setup form
    /// accepts-but-never-echoes it, §4 #20). Absent from NVS on a device provisioned before it existed,
    /// where getString leaves it empty — the behaviour-preserving default (pwncrack simply off). Validated
    /// separately, never folded into validateCredentials(): a bad or empty pwncrack key must not gate the
    /// wpa-sec association triad, exactly as the webhook URL does not.
    char pwncrackKey[kMaxPwncrackKeyLen + 1];
};

/**
 * @brief Load the stored triad into @p out and report whether it is usable.
 *
 * Returns true only when all three fields were present in NVS *and* pass validateCredentials()
 * — a half-written or corrupt record reads as "not provisioned" so the boot gate opens the
 * portal rather than trying to associate with junk. @p out is fully overwritten either way (a
 * zeroed record on false), so a caller never reads a stale stack buffer.
 */
bool loadProvisioning(ProvisioningRecord& out);

/**
 * @brief Validate @p record and, only if usable, write all three fields to NVS. The sole writer.
 *
 * Returns false without touching NVS when the triad fails validateCredentials(), so an invalid
 * form submission can never overwrite a good stored record (fail loud, no partial write). On a
 * valid record every field is written, so the store is always a complete triad or the previous
 * one — never a mix.
 */
bool persistProvisioning(const ProvisioningRecord& record);

/**
 * @brief Erase the stored triad, forcing the next boot into the portal (re-provisioning).
 */
void clearProvisioning();

/**
 * @brief Set the stored triad to exactly @p seed: persist it if valid, otherwise clear any triad
 *        already in NVS. Composes persistProvisioning()/clearProvisioning() (no direct NVS access),
 *        so the store stays a single-writer seam (invariant #6).
 *
 * Used by the compile-time `SAPPER_TEST_HOOKS` seed (main.cpp): a hooks build with no credential
 * flags seeds an empty (invalid) triad, and clearing on that failure makes the store
 * deterministically reflect the build's OWN flags — an empty seed routes to the portal instead of
 * silently inheriting credentials a prior flash left in NVS (ADR-0008, fail loud).
 */
void seedProvisioning(const ProvisioningRecord& seed);

}  // namespace sapper
