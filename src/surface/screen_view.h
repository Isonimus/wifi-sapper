/**
 * @file screen_view.h
 * @brief The pure view-model the screen surface produces and the renderer consumes (ADR-0025).
 *
 * ScreenView names WHAT the panel should show, never how: no pixel coordinates, fonts, or colours. The
 * pure ScreenToastSurface computes one of these from the bus facts + the clock, and pushes it to the
 * abstract ScreenRenderer only when it changes. The device renderer turns it into glyphs; a fake
 * renderer records it so the policy is host-tested on the model, not on draw calls (ADR-0025 decision
 * 2). It is a POD — no heap, no hardware — so it compiles and is asserted on the native lane.
 */
#pragma once

#include <cstdint>
#include <cstring>

#include "net/cracked_result.h"     // kCrackedEssidCap — the ESSID bound the toast copies within.
#include "net/hunt_snapshot.h"      // HuntPhase — the live-hunt section the HUD renders (ADR-0033).
#include "surface/battery_model.h"  // BatteryLevel — the coarse charge bucket the HUD icon shows (ADR-0091).

namespace sapper {

/// What the appliance is doing, for the HUD status line. Mirrors the LED's coarse status (ADR-0025
/// decision 4): Working while off-air in a drain, then the resting state the last cycle produced.
enum class ScreenStatus : uint8_t {
    Booting,   ///< Before the first drain — the initial state begin() shows.
    Hunting,   ///< Sniffing for handshakes (the healthy resting state).
    Working,   ///< Off-air in an STA window: associating, uploading, syncing.
    Degraded,  ///< The last cycle could not associate — connectivity is the actionable problem.
    Fault,     ///< The engine could not re-enter promiscuous mode after a drain — a hard fault.
};

/// A formatted BSSID is 17 chars ("AA:BB:CC:DD:EE:FF") plus a NUL.
constexpr size_t kBssidTextCap = 18;

/// Which banner the toast slot is showing, so the renderer picks the label (ADR-0031 decision 4). One
/// slot renders both: a freshly captured handshake (CAPTURED) or a freshly recovered password
/// (CRACKED). Only meaningful while ScreenView::toastActive is true.
enum class ToastKind : uint8_t {
    Captured,  ///< A handshake was just enqueued for upload (frequent; a brief banner).
    Cracked,   ///< A password was just recovered (rare; the bigger news, outranks a capture).
};

/**
 * @brief The complete state of the panel at one moment. Compared field-by-field for render-on-change.
 *
 * All counters are cumulative over the device's run and derived only from bus facts (invariant #13):
 * no capture-queue depth appears, because the bus carries none. The toast carries the ESSID and BSSID
 * of a freshly cracked network and, by construction, NO password field — the recovered PSK cannot
 * reach the panel (ADR-0025 decision 4; mirrors ADR-0023's structural no-PSK guarantee).
 */
struct ScreenView {
    ScreenStatus status = ScreenStatus::Booting;
    uint32_t uploaded = 0;      ///< This run's accepted + duplicate uploads (terminal successes).
    uint32_t crackedTotal = 0;  ///< Lifetime cracked networks, from the persisted manifest (ADR-0118).
    bool haveSynced = false;    ///< At least one SyncCompleted fact has arrived.
    bool lastSyncOk = false;    ///< The last sync succeeded.
    uint32_t lastSyncNew = 0;   ///< New passwords the last sync announced.
    bool heartbeat = false;     ///< Liveness pulse; alternates ~1 Hz so a live HUD is not a frozen one.
    bool toastActive = false;   ///< A banner (CAPTURED or CRACKED) is currently shown over the HUD.
    ToastKind toastKind = ToastKind::Cracked;  ///< Which banner is shown; read only when toastActive.
    char toastEssid[kCrackedEssidCap] = {0};  ///< The banner network's name (printable-filtered).
    char toastBssid[kBssidTextCap] = {0};     ///< Its BSSID, formatted "AA:BB:CC:DD:EE:FF".

    // --- Live hunt section (ADR-0033): what the appliance is doing right now, pulled from the engine.
    bool huntShown = false;                   ///< A hunt source is wired; render the live line (else hide it).
    HuntPhase huntPhase = HuntPhase::Idle;    ///< SCAN while Discovering; the target line while Capturing.
    uint8_t huntChannel = 0;                  ///< The parked channel.
    uint32_t huntDiscovered = 0;              ///< APs seen this sweep (shown on the SCAN line).
    char huntSsid[33] = {0};                  ///< The captured network's name (printable-filtered; empty = hidden).
    char huntBssid[kBssidTextCap] = {0};      ///< Its BSSID, formatted; the fallback label for a hidden SSID.
    bool huntHasBeacon = false;               ///< B/M1..M4 indicators — highlighted when present.
    bool huntHasM1 = false;
    bool huntHasM2 = false;
    bool huntHasM3 = false;
    bool huntHasM4 = false;
    RssiLevel huntRssi = RssiLevel::Unknown;  ///< Target signal, coarse bucket (ADR-0116 #5); Unknown hides it.
    bool huntHasPmkid = false;                ///< The clientless PMKID badge lights (ADR-0110 / ADR-0116 #4).
    bool huntExhausted = false;               ///< No eligible targets remain (all cracked/submitted/open/cooled):
                                              ///< the SCAN line shows a warning so a scanning board explains itself
                                              ///< (slice-0145). Debounced in the surface; drawn in the body region
                                              ///< (never over the armed-TX header chips, ADR-0116 clause d).

    // --- Armed-TX indicator (ADR-0116 decision 6): whether the unit is actively transmitting, a persistent
    // header indicator the CAPTURED/CRACKED banner must never occlude. Static from the provisioning record,
    // set at huntLoopBegin (not pulled), so they ride the view every render.
    bool armedDeauth = false;                 ///< Deauth is armed (ADR-0029): the red `D` header chip.
    bool armedSolicit = false;                ///< PMKID solicitation is armed (ADR-0110): the amber `P` chip.

    // --- Battery indicator (ADR-0091): a coarse charge icon on a board with a measured gauge. Only the
    // bucket is compared (below), so raw-millivolt dither between samples never forces a re-render.
    bool batteryShown = false;                       ///< A calibrated gauge is wired; draw the icon (else hide).
    BatteryLevel batteryLevel = BatteryLevel::Unknown;  ///< The coarse charge bucket the icon fill reflects.
    bool charging = false;                           ///< The cell is charging (a charge-sensing gauge only); tints the icon fill (ADR-0151).

    /// Field-by-field equality: the surface renders only when the displayed state actually changes, so
    /// the panel sees discrete updates rather than a per-tick redraw (ADR-0025 decision 2).
    bool operator==(const ScreenView& o) const {
        return status == o.status && uploaded == o.uploaded && crackedTotal == o.crackedTotal &&
               haveSynced == o.haveSynced && lastSyncOk == o.lastSyncOk &&
               lastSyncNew == o.lastSyncNew && heartbeat == o.heartbeat &&
               toastActive == o.toastActive && toastKind == o.toastKind &&
               std::strcmp(toastEssid, o.toastEssid) == 0 &&
               std::strcmp(toastBssid, o.toastBssid) == 0 &&
               huntShown == o.huntShown && huntPhase == o.huntPhase && huntChannel == o.huntChannel &&
               huntDiscovered == o.huntDiscovered && huntHasBeacon == o.huntHasBeacon &&
               huntHasM1 == o.huntHasM1 && huntHasM2 == o.huntHasM2 && huntHasM3 == o.huntHasM3 &&
               huntHasM4 == o.huntHasM4 && huntRssi == o.huntRssi && huntHasPmkid == o.huntHasPmkid &&
               huntExhausted == o.huntExhausted &&
               std::strcmp(huntSsid, o.huntSsid) == 0 &&
               std::strcmp(huntBssid, o.huntBssid) == 0 &&
               armedDeauth == o.armedDeauth && armedSolicit == o.armedSolicit &&
               batteryShown == o.batteryShown && batteryLevel == o.batteryLevel && charging == o.charging;
    }
    bool operator!=(const ScreenView& o) const { return !(*this == o); }
};

}  // namespace sapper
