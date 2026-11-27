/**
 * @file maintenance_portal.cpp
 * @brief The Maintenance-phase dashboard SoftAP (ADR-0039). Device-only.
 */
#ifndef UNIT_TEST

#include "net/maintenance_portal.h"

#include <WiFi.h>
#include <esp_mac.h>

#include <cstdlib>

#include "net/captive_portal.h"      // kSoftApPassword — the published fallback AP passphrase.
#include "net/dashboard.h"           // buildDashboardHead, appendCrackedRow, kDashboardControls/Foot
#include "net/filesystem_mount.h"    // filesystemReformatCount: the durable FS-health breadcrumb (ADR-0074)
#include "net/provisioning_form.h"   // SetupFormModel, buildSetupForm, resolveProvisioningUpdate, parse
#include "net/web_arg_reader.h"      // WebServerArgReader — the device FormArgReader adapter (ADR-0114)

namespace sapper {
namespace {

constexpr uint8_t kDnsPort = 53;
constexpr char kDnsWildcard[] = "*";

constexpr char kResumeHtml[] =
    "<!DOCTYPE html><html><body><h2>Resuming.</h2>"
    "<p>The Sapper is rebooting to hunt.</p></body></html>";

constexpr char kSavedHtml[] =
    "<!DOCTYPE html><html><body><h2>Saved.</h2>"
    "<p>The Sapper is rebooting to hunt with the new configuration.</p></body></html>";

/// Choose the Maintenance AP passphrase (ADR-0039 decision 6): the operator's value when it is a usable
/// non-empty WPA2 passphrase, else the published default. An invalid stored value (which the portal
/// save-path rejects) also falls back rather than being handed to WiFi.softAP() to drop to an open AP.
const char* effectiveApPass(const char* maintenancePass) {
    if (maintenancePass != nullptr && maintenancePass[0] != '\0' &&
        isUsableMaintenancePass(maintenancePass)) {
        return maintenancePass;
    }
    return kSoftApPassword;
}

}  // namespace

bool MaintenancePortal::begin() {
    // Read the SoftAP MAC from efuse (valid before WiFi starts, unlike the interface MAC), same as the
    // captive portal. The Maintenance AP carries a DISTINCT "Sapper-Maint-XXXX" identity (ADR-0055) so it
    // is never mistaken for the provisioning portal's "Sapper-XXXX" (e.g. the STA-fail fallback).
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    formatMaintenanceApSsid(mac, m_ssid);

    WiFi.mode(WIFI_AP);
    if (!WiFi.softAP(m_ssid, effectiveApPass(m_creds.maintenancePass))) {
        return false;  // fail loud: no AP means no dashboard — the caller reports [FATAL].
    }
    const IPAddress apIp = WiFi.softAPIP();
    m_dns.start(kDnsPort, kDnsWildcard, apIp);

    // Read the durable FS-reformat breadcrumb ONCE here, on this shallow boot-phase stack, not per
    // dashboard request: an NVS open nested under the WebServer handler frames was part of what overflowed
    // the 8 KB loopTask stack in handleRoot. It cannot change during a Maintenance session (no reformat
    // happens while parked), so a value cached at entry is correct (ADR-0074 decision 4).
    m_fsReformatCount = filesystemReformatCount();

    m_http.on("/", HTTP_GET, [this]() { handleRoot(); });
    m_http.on("/config", HTTP_GET, [this]() { handleConfig(); });
    // The two mutating controls are POST only (ADR-0043 decision 3, §4 #23): a GET reaches only the
    // read pages, so an OS captive-check probe or a browser prefetch cannot reboot or re-provision.
    m_http.on("/resume", HTTP_POST, [this]() { handleResume(); });
    m_http.on("/save", HTTP_POST, [this]() { handleSave(); });
    // Any other path (OS captive-check URLs included) also serves the dashboard, so opening a browser
    // lands on it directly. GET only by construction — onNotFound covers all methods, but the mutating
    // routes above are registered HTTP_POST, so an unmatched GET falls here (a safe read).
    m_http.onNotFound([this]() { handleRoot(); });
    m_http.begin();
    return true;
}

void MaintenancePortal::handle() {
    m_dns.processNextRequest();
    m_http.handleClient();
}

bool MaintenancePortal::consumeActivity() {
    const bool served = m_activity;
    m_activity = false;
    return served;
}

void MaintenancePortal::handleRoot() {
    m_activity = true;  // a request keeps the dashboard alive against the no-activity backstop.

    DashboardStats stats;
    stats.recoveredCount = m_manifest.size();
    stats.captureQueueDepth = m_queueDepth;
    stats.deauthArmed = m_creds.deauthEnabled;
    stats.everSynced = !m_manifest.isFresh();  // the persisted fresh flag, not a RAM last-sync status.
    stats.fsReformatCount = m_fsReformatCount;  // cached at begin(), ADR-0074 decision 4 (no per-request NVS).

    // The render buffers (5 KB together) live on the HEAP, not the 8 KB Arduino loopTask stack this handler
    // runs on. Parked on the stack, under the WebServer frames above and (formerly) an NVS open below, they
    // overflowed it and tripped the stack canary on the first browser connect. The serve is single
    // threaded, so a per-request malloc/free is fine for a human-paced dashboard; fail loud on a null alloc
    // (§3): a 500, never a truncated or partial page. Heap not static .bss keeps this DRAM-tight board's
    // static budget intact (ADR-0082).
    char* head = static_cast<char*>(malloc(kDashboardHeadBufSize));
    char* row = static_cast<char*>(malloc(kDashboardRowBufSize));
    if (head == nullptr || row == nullptr) {
        free(head);
        free(row);
        m_http.send(500, "text/html", "<h2>Out of memory rendering the dashboard.</h2>");
        return;
    }

    if (buildDashboardHead(stats, head, kDashboardHeadBufSize) == 0) {
        // The head outgrew its buffer (a bug, not data — the rows stream separately): serve an error,
        // never a truncated page (§3, fail loud).
        free(head);
        free(row);
        m_http.send(500, "text/html", "<h2>Could not render the dashboard.</h2>");
        return;
    }

    // Stream the page: chunked so the up-to-256-entry account is never held whole in RAM (dashboard.h).
    m_http.setContentLength(CONTENT_LENGTH_UNKNOWN);
    m_http.send(200, "text/html", head);

    for (size_t i = 0; i < m_manifest.size(); ++i) {
        const CrackedEntry* entry = m_manifest.entryAt(i);
        if (entry == nullptr) break;  // count changed under us: stop rather than read a stale slot.
        if (appendCrackedRow(entry->result, row, kDashboardRowBufSize) == 0) {
            // Unreachable for a valid CrackedResult (the row buffer is sized for the worst case), so a 0
            // here is a bug: surface it on serial and skip the row rather than corrupt the stream.
            Serial.println("[MAINT] row render overflow — skipping an entry");
            continue;
        }
        m_http.sendContent(row);
    }
    m_http.sendContent(kDashboardControls);  // closes the table, then the resume form + /config link.
    m_http.sendContent(kDashboardFoot);      // closes the document.
    free(head);
    free(row);
}

void MaintenancePortal::handleConfig() {
    m_activity = true;  // opening the config form keeps the dashboard alive against the backstop.

    // Render the setup form from the *stored* record so the armed/notify toggles show their real state
    // and a re-save does not silently reset them (ADR-0037). The model carries no secret string, so no
    // provisioned secret can reach the served HTML (§4 #20) — only the "a secret is stored" flags. The
    // record was loaded once via loadProvisioning() (§4 #6) and injected; Maintenance is entered only for
    // a provisioned device (ADR-0039 decision 2), so there is always a stored record here.
    SetupFormModel model = {};
    model.deauthArmed = m_creds.deauthEnabled;
    model.pmkidSolicit = m_creds.pmkidSolicit;  // the second active-TX arm (ADR-0110 #5d).
    model.qosNullStim = m_creds.qosNullStim;    // the third active-TX arm (ADR-0132).
    model.btmSteer = m_creds.btmSteer;          // the fourth active-TX arm (ADR-0134).
    model.notifyCaptured = m_creds.notifyCaptured;
    model.notifyCracked = m_creds.notifyCracked;
    model.notifySyncError = m_creds.notifySyncError;
    model.hasStoredNetwork = m_creds.ssid[0] != '\0';  // SSID blank -> keep current Wi-Fi (ADR-0106).
    model.hasStoredKey = m_creds.key[0] != '\0';
    model.hasStoredWebhook = m_creds.webhookUrl[0] != '\0';
    model.hasStoredMaintenancePass = m_creds.maintenancePass[0] != '\0';
    model.hasStoredPwncrackKey = m_creds.pwncrackKey[0] != '\0';  // pwncrack second backend (ADR-0109 #46).
    // Prefill the screen-dim delays (ADR-0093) so the form shows the stored values and a re-save preserves
    // them — like the captive portal's handleRoot. Omitting this (with handleSave not parsing them back)
    // was the Maintenance /config re-save-wipes-dimming defect ADR-0114 fixes; both halves mirror the
    // captive portal now. These are config, not secrets, so rendering the value is safe (§4 #20).
    model.screenDimAfterSec = m_creds.screenDimAfterSec;
    model.screenOffAfterSec = m_creds.screenOffAfterSec;

    // Heap, not the 8 KB loopTask stack: a 5 KB buffer on the stack under the WebServer frames overflows it
    // (same cause as handleRoot). Single-threaded serve, so malloc/free per request is fine; fail loud on a
    // null alloc (§3).
    char* html = static_cast<char*>(malloc(kSetupFormBufSize));
    if (html == nullptr) {
        m_http.send(500, "text/html", "<h2>Out of memory rendering the setup form.</h2>");
        return;
    }
    if (buildSetupForm(model, html, kSetupFormBufSize) == 0) {
        free(html);
        m_http.send(500, "text/html", "<h2>Could not render the setup form.</h2>");  // fail loud (§3).
        return;
    }
    m_http.send(200, "text/html", html);
    free(html);
}

void MaintenancePortal::handleSave() {
    m_activity = true;

    // Parse the whole submission through the one pure seam both portals share (ADR-0114), sharing the
    // field list as well as the pure merge policy: it reads every field including the two screen-dim
    // delays this handler dropped before ADR-0114 (the re-save-wipes-dimming defect). Over-length any
    // field -> reject rather than store a truncation.
    WebServerArgReader args(m_http);
    ProvisioningRecord submitted = {};
    bool openNetwork = false;
    if (parseSetupFormSubmission(args, submitted, openNetwork) != FormParseError::None) {
        m_http.send(400, "text/html", "<h2>A field is too long.</h2><p><a href='/config'>Back</a></p>");
        return;
    }

    // Merge over the stored record (ADR-0037/ADR-0106): a blank key/webhook/maintpass keeps its stored
    // value and a blank SSID keeps the whole Wi-Fi pair (the light-touch edit this route exists for); the
    // toggles come from the submission. Maintenance always has a stored record.
    ProvisioningRecord record = {};
    resolveProvisioningUpdate(submitted, m_creds, /*hasStored=*/true, openNetwork, record);

    if (validateCredentials(record.ssid, record.pass, record.key) != CredentialError::None) {
        m_http.send(400, "text/html", "<h2>Invalid credentials.</h2><p><a href='/config'>Back</a></p>");
        return;
    }
    // Reject a new network entered with no passphrase and Open unticked (ADR-0106): the silent-open brick
    // this route was most exposed to (an operator flipping a toggle who retyped the SSID but not the pass).
    // After validateCredentials, which owns the empty-SSID/key and length messages and accepts an empty
    // pass as open, so this guard is what finally catches the forgotten passphrase.
    if (validateNetworkEntry(submitted.ssid, submitted.pass, openNetwork, /*hasStored=*/true) !=
        NetworkEntryError::None) {
        m_http.send(400, "text/html",
                    "<h2>Enter a passphrase for the network, or tick &quot;Open network&quot;.</h2>"
                    "<p><a href='/config'>Back</a></p>");
        return;
    }
    if (record.webhookUrl[0] != '\0' && !isUsableWebhookUrl(record.webhookUrl)) {
        m_http.send(400, "text/html",
                    "<h2>Webhook URL must be an https:// address.</h2><p><a href='/config'>Back</a></p>");
        return;
    }
    if (!isUsableMaintenancePass(record.maintenancePass)) {
        m_http.send(400, "text/html",
                    "<h2>Maintenance passphrase must be at least 8 characters.</h2>"
                    "<p><a href='/config'>Back</a></p>");
        return;
    }
    if (!persistProvisioning(record)) {
        // The store validated the same triad, so a failure here is NVS, not the input — fail loud (§3).
        m_http.send(500, "text/html", "<h2>Could not save to storage.</h2>");
        return;
    }

    m_http.send(200, "text/html", kSavedHtml);
    m_pendingReboot = true;  // reboot into Station after the response flushes (the loop does it, §4 #23).
}

void MaintenancePortal::handleResume() {
    m_activity = true;
    m_http.send(200, "text/html", kResumeHtml);
    // A reboot-scoped intent, not a live engine action (ADR-0043 #23): a clean power-on without BOOT
    // re-enters Station via the boot gate, and its always-due scheduler syncs on the first window.
    m_pendingReboot = true;
}

}  // namespace sapper

#endif  // UNIT_TEST
