# Changelog

Notable shipped changes, newest first. A **hand-maintained** operator-facing record in the
style of the parent Adversary's changelog: each entry states the user- or dev-visible change in
plain language, with the slice and/or ADR that shipped it in parentheses. It complements the
per-tag GitHub Releases (the machine record of binaries and checksums, cut by `release.yml` on
each `v*` tag, ADR-0095); this file is the curated human narrative. A live document
(stele:ADR-0010), updated in the same change that ships a user- or dev-facing feature, and a new
`## <date> (vX.Y.Z)` block is added when a version is tagged.

---

## 2026-12-30 (v0.6.0)

- **The M5Stack StickS3 is now a supported board.** The StickS3 (an ESP32-S3 with 8 MB of PSRAM, a 240x135 colour screen, two buttons, and native USB) runs the full firmware. It introduces no new interaction model: it reuses the T-embed's PSRAM handling for the recovered-password store and the M5StickC Plus2's small-screen HUD and side-button hold for Maintenance entry. It also shows a battery indicator on the HUD, read a different way than the other boards: the StickS3 has no battery ADC pin, so instead of reading a pin through a resistor divider the appliance reads the cell voltage directly from the on-board M5PM1 power-management chip over I2C, driving the same battery icon and `[BATT]` diagnostic the other boards use (a coarse charge level, not a percentage). The M5PM1 also reports whether the cell is charging, so on the StickS3 the battery icon fill turns cyan while charging (on USB) and reverts to green, or amber when low, once unplugged; the other boards read their battery on a plain pin with no charging sense, so they show the level without that tint. First flashed and proven on hardware, with the battery level and charging tint confirmed on the panel (board support first shipped this release; battery gauge slice-0150/ADR-0149 and charging indicator slice-0152/ADR-0151, both extending the battery indicator of ADR-0091).

- **A board with a screen now shows the battery level on the Maintenance screen too.** Until now the battery level appeared only on the live hunt HUD; a unit parked in Maintenance (serving its recovered-results dashboard) showed the access-point name, URL, and recovered count on its panel but not its remaining power. The Maintenance panel now adds a `Battery: <level>` line below the recovered count, coloured by charge state (cyan while charging, red when critical, amber when low, otherwise green), with a "(charging)" suffix while on USB, and it refreshes while the unit sits parked so a unit picked up after a while shows its current charge rather than an entry-time snapshot. Boards with no readable battery are unchanged (no line shown). Useful for an operator physically holding a suspended unit (slice-0153, ADR-0091; proven on a StickS3).

- **A hidden (cloaked) network is no longer captured, uploaded, or retried forever.** A hidden access point beacons with an empty network name, and both cracking services (wpa-sec and pwncrack) need the network name to turn a captured handshake into a crackable hash, so a handshake from a hidden network can never be cracked by this appliance. Until now the hunt would still capture one, queue it, and upload it to wpa-sec, which rejected it ("No valid handshakes/PMKIDs found") on every single sync window, wasting that airtime indefinitely (seen on a StickS3 in the field: two clientless-PMKID captures from a hidden AP re-uploading on every drain). The hunt now skips a hidden network in target selection like it skips an open one, and a hidden-network handshake is no longer treated as a valid capture, so it is never queued or uploaded. Hidden networks are a deliberate coverage forfeit for this appliance (it only ever learns a network name from the beacon). A hidden capture already stuck in a device's queue from before this fix is now cleared automatically at the next upload drain (see the next entry) (ADR-0146; diagnosed with on-device response-body and pcap dumps).

- **A queued capture that can no longer be cracked is dropped at the next upload instead of being retried forever.** Before uploading a waiting capture, the appliance now re-checks that it is still crackable (it re-derives the handshake from the stored file and applies the current validity rules). A capture that no backend can use, a hidden-network capture already on a device from before the fix above, or an older malformed pairing stored by a previous firmware, used to be uploaded to wpa-sec on every sync, rejected every time, and never removed, so it looped indefinitely and wasted the upload window. Such a capture is now dropped at that first drain (no reboot needed), while a normal valid capture uploads exactly as before. This also closes a stale assumption that wpa-sec could still crack a hidden-network capture from the raw file (ADR-0147; the two StickS3 captures stuck from before the hidden-network fix clear on the next drain).

- **A board with a screen now says why it is only scanning when it has run out of networks to attack.** When every network the appliance can see has already been cracked, already had a handshake submitted, is open (nothing to capture), or is briefly in its post-miss cooldown, the hunt correctly sits in endless re-discovery with nothing to capture: healthy behaviour, but on the HUD it looked identical to a hang (a silent SCAN line forever). The SCAN line now turns amber and reads "no targets" once that state has held for about ten seconds (a debounce, so a single empty sweep does not flash it), and returns to the normal "N seen" line the moment a fresh target appears. The note sits in the body of the HUD and never covers the armed-transmit indicators. Diagnosed on a StickS3 in a small, fully-cracked neighbourhood (slice-0145, ADR-0033/ADR-0116).

## 2026-12-19 (v0.5.2)

- **A captured handshake can no longer be silently lost to a stray later frame on a busy or solicit-armed target.** The capture core keeps only the latest first and second handshake messages for the target, and checks they belong to one exchange at upload time, not when they arrive. So a good pair could form and then, inside the same brief interval before the capture was drained, a second client's second message (or a first message the clientless-PMKID solicitation elicited from the access point to our own spoofed address) would overwrite a half and flip the already-valid capture back to invalid: no bad upload resulted, but the handshake was quietly discarded and the hunt kept going as if nothing had been caught. Once a valid pair forms, both halves are now frozen for the rest of the capture window, so a late stray frame cannot clobber it; a still-incomplete capture keeps accumulating as before. Affects only what gets kept, not what gets uploaded (slice-0144, ADR-0143; ports the sibling Adversary v0.13.3 item (b), broadened to cover the solicited-first-message case).

- **Armed deauth no longer kicks the client during the handshake it just provoked, so an induced four-way is less likely to be lost.** With deauth armed, the broadcast burst used to fire on a fixed timer regardless of what was being received, so a burst landing in the gap between the first and second handshake messages would knock the client offline before the exchange completed, nullifying the very four-way the deauth induced. The hunt now pauses the deauth burst for a short listen window (1.5 s) whenever a handshake message arrives from the target (the first or third message, which mean the exchange is live), letting it finish before deauthing resumes; the burst spacing is otherwise unchanged. This only affects a deauth-armed hunt and changes nothing about passive capture or the other levers (slice-0142, ADR-0141; ports adversary:ADR-0245).

- **An access point that advertises a placeholder (all-zero) PMKID no longer produces an uncrackable capture.** Some access points put a well-formed PMKID field in the first handshake message whose 16-byte value is all zeros: a placeholder, not a real PMKID. The capture core used to accept those bytes as a PMKID, so the hunt treated the window as done, emitted a syntactically valid but uncrackable hashcat line for the pwncrack backend, and stopped looking for a real handshake. An all-zero PMKID is now rejected at extraction, so such a capture is treated as "no PMKID" everywhere (no bogus line is uploaded, and the window keeps hunting for a real four-way or a genuine PMKID). A PMKID with any non-zero byte is unchanged (slice-0140, ADR-0110; ports the sibling Adversary v0.13.3 all-zero guard).

- **wpa-sec uploads are recognized against the current server again, so a successful upload stops being misread as a failure.** hcxpcapngtool 6.x changed wpa-sec's reply wording: the EAPOL pair count now appears on an `EAPOL pairs (total): N` line and the old `written to 22000 hash file` EAPOL line the Sapper keyed on is gone. Against the upgraded server every accepted upload was therefore classified Rejected, so the capture was never marked submitted, the submitted-gate never engaged, and the hunt re-uploaded the same not-yet-cracked network every cycle. This wasted airtime and TLS rather than losing data (wpa-sec still received the handshake, and the separate cracked-results sync still worked), but the submitted-gate was effectively dead. The classifier now also reads the new `EAPOL pairs (total)` count and the new presence-only `PMKID written to 22000 hash file` marker, while keeping the legacy format for mirrors still on older hcxpcapngtool, all within the existing no-heap streaming read. Re-confirmed on air against the live server (a real capture uploaded and classified Accepted on an M5StickC Plus2). Ports the sibling Adversary's v0.14.0 fix (slice-0139, ADR-0138).

## 2026-12-01 (v0.5.1)

- **Published factory and app images now use hyphens, not underscores, in their versioned names, so they upload to M5Burner without a manual rename.** M5Stack's M5Burner upload form rejects a filename with an underscore, so boards whose PlatformIO env carries one (`m5stickc_plus2`, `t_embed`, `cyd_3248s035c`, `atom_echo`) produced release assets like `sapper-m5stickc_plus2-v0.5.0-factory.bin` that had to be renamed by hand before upload. The release workflow now emits the versioned assets with a hyphenated board token (`sapper-m5stickc-plus2-...`), matching M5Stack's own convention (e.g. `adversary-cardputer-...`). Only the published versioned names changed: the web-flasher stable names, the per-board web manifests, and the GitHub Pages deploy still key off the underscored env, so the one-click web flasher is untouched. No firmware behaviour changed; the image bytes are identical to v0.5.0 (the v0.5.0 images boot and run, verified on a real Cardputer and M5StickC Plus2 via the web flasher). This is a release-infrastructure fix only.

## 2026-11-28 (v0.5.0)

- **CI now runs a pinned, built-from-source cppcheck instead of whatever the runner ships, so static analysis is reproducible.** The static-analysis gate used to install cppcheck with `apt`, so a runner-image refresh silently bumped the analyzer; twice in one day a cppcheck version change (a renamed check, then a new over-cautious one) turned a green build red on code that had not changed. CI now builds a pinned **cppcheck 2.13.0** from source (cached, so the compile is paid only on a first build or a real bump), the same version to install locally, and a new `npm run cppcheck` runs the identical check on your machine. The pinned version lives in one place in the workflow, a bump is a deliberate edit, and a test fails the build if the CI pin and the documented local version ever drift apart (ADR-0136, superseding the apt step of ADR-0051).

- **A fourth, experimental capture lever: 802.11v BTM steering nudges clients of a PMF-protected access point to roam.** Alongside deauth, PMKID solicitation, and QoS-Null, the hunt gains a fourth optional, default-off switch in the setup portal: BTM steering. When armed, and only against an access point that requires Protected Management Frames (where a deauth is useless), it broadcasts one spoofed 802.11v "BSS Transition Management" request naming a bogus access point to roam to; a client that honours it drops its current connection and, reconnecting to the real access point, hands over a handshake. One frame is sent per target (never a burst), after a short delay that lets passive capture and PMKID solicitation go first, and it needs no visible client (the request is broadcast, so it can also surface a quiet one). This is labelled **experimental on purpose**: whether a spoofed, unprotected transition request is actually honoured under PMF is unproven on real client stacks, so the switch transmits the frame (that part is verified) but whether it makes any client roam is an open question tracked for a field test, not a claim. Like the other three levers it is visible to intrusion-detection, ships off, and must be armed deliberately. Authorized use only (slice-0135, ADR-0134; ports adversary:ADR-0153).

- **A new, quieter capture lever: QoS-Null stimulation nudges a client that deauth cannot reach.** Alongside the existing deauth and PMKID-solicitation arms, the hunt gains a third optional, default-off switch in the setup portal: QoS-Null stimulation. When armed, and against an access point where a client has been seen, it spoofs that client's address and streams tiny "null data" frames that toggle the client's power-save state, prodding the access point to flush buffered traffic (a queued key refresh) or drop the client into a fresh reconnection, either of which can yield a handshake. Because these are data frames, they are not blocked by Protected Management Frames (802.11w), so this reaches a PMF-required access point that a deauth cannot, and a PMF access point with a visible client is no longer deprioritised when this lever is armed. It only acts on an access point whose client has actually been observed (there is no real client to impersonate otherwise), it never pauses the hunt, and like the other two active levers it ships off and must be armed deliberately. Note: it is visible to intrusion-detection, not a stealth technique. Authorized use only (slice-0133, ADR-0132; ports adversary:ADR-0159).

- **The hunt now ranks every access point by a single score instead of a coarse signal cutoff, and gives up on a dead one for longer each time it fails.** The old target order was a two-bucket split at a fixed signal strength, and a never-capturing AP was shelved for a fixed number of rounds. Both are replaced: each AP now gets a composite score (signal strength, whether a client is in sight when deauth is armed, a penalty for a PMF access point that can only be deauthed, and a penalty for repeated empty windows), and the hunt attempts the highest-scoring one first while still trying every reachable AP in turn. A repeatedly-empty AP is now skipped on a cooldown that doubles each miss (one minute, then two, up to fifteen), so a genuinely dead AP is retried rarely while a briefly-idle one comes back sooner; a capture (four-way or a solicited PMKID) clears it instantly. A zero-client AP is never penalised, so the clientless PMKID route is never starved (slice-0131, ADR-0130, superseding ADR-0068 and ADR-0070).

- **The hunt now notices how many clients an access point has.** Groundwork for a smarter target choice: the AP registry now counts the distinct stations it sees exchanging data frames with each discovered access point, so a later scoring change can favour an AP with clients in sight (where a deauth can force a handshake) over a beacon-only one (better solicited clientlessly). No behaviour changes yet: the count is recorded and read by nothing but its tests, and a zero count will never be allowed to starve the clientless PMKID route (slice-0129, ADR-0128).

- **The hunt no longer wastes a deauth on an access point that requires Protected Management Frames.** An armed deauth against a PMF-Required (802.11w) AP is silently dropped by its stack, so the burst was spent for nothing; the hunt now reads the PMF bit from the beacon and suppresses the deauth there while still capturing the AP passively and, if armed, soliciting a PMKID (the PMF-exempt route). Non-PMF access points are deauthed exactly as before (slice-0127, ADR-0126).

- **The firmware now builds against the owned `esp32-arduino-adv-libs` v0.1.1 instead of the third-party
  Bruce precompiled blob, and the local deauth-weaken build step is gone.** Every board's libs package pins
  the owned build, which ships the weak `ieee80211_raw_frame_sanity_check` baked in, so the
  `scripts/weaken_deauth_pre.py` link-time `objcopy` hook is no longer needed and is deleted. How the unit
  behaves is unchanged: the raw-TX capability and the default-off deauth arm are the same; this is a
  build-provenance and maintenance change (an auditable, self-owned RF-stack build, no dependency on one
  third-party maintainer's release cadence). This re-adopts the owned build after the earlier v0.1.0 attempt
  was reverted for an esp32 PSRAM boot crash (patch #2, since withdrawn upstream); v0.1.1 carries the
  weak-symbol patch alone and was boot-verified on an esp32 and an esp32s3 board before merge. (slice-0125;
  ADR-0124, superseding the reverted ADR-0121/ADR-0123 adoption)

## 2026-11-12 (v0.4.0)

- **Fixed: a freshly flashed unit no longer reboots when you connect to its setup Wi-Fi.** On an
  unprovisioned device, joining the `Sapper-XXXX` setup access point crashed the unit the instant your
  phone connected (a Core-1 Double exception), so first-boot provisioning was impossible on the affected
  boards. The cause was the setup-page buffer being built on the small main-loop stack, which overflowed
  under the web server when the phone's captive-portal check hit the page on connect; the buffer now lives
  on the heap, matching the Maintenance portal. Pre-existing (reproduced on v0.3.0), not caused by the HUD
  redesign. (slice-0120; ADR-0006)
- **The hunt HUD is redesigned for a one-second glance.** The screen is now a fixed stack of four bands
  (header / status / live body / footer) where only the body changes with what the unit is doing, so the
  eye learns where to look. New at-a-glance data: the capturing target's **signal strength** as a small
  bar glyph, a **PMKID badge** that lights on the clientless-capture path (set apart from the B/M1-M4 row,
  which it is not part of), and a persistent **armed-TX indicator** in the header, a red `D` when deauth is
  armed and an amber `P` when PMKID solicitation is armed, so you can always see at a glance whether the
  unit is transmitting. The CAPTURED/CRACKED banner is now constrained to the body area so it can never
  cover that safety indicator. The **cracked counter is now the lifetime total** from the on-device
  manifest, so it no longer resets to zero on reboot (the upload counter stays per-run). (slice-0119;
  ADR-0116, ADR-0118)
- **Fixed: the hunt HUD no longer mangles the capturing line on the small panels (Cardputer,
  M5StickC Plus2).** The target name (or BSSID when the network is hidden) and the handshake-progress
  indicators shared a single row, so a 17-char BSSID painted straight over the indicator markers. The
  target now has its own full-width row and the indicators their own row below it, so the overlap is
  impossible by construction, not by tuning. The indicators are relabelled from `B 1 2 3 4` to
  `B M1 M2 M3 M4` (the EAPOL message names) on every board, and a long name is clamped to the row
  width instead of overrunning the panel. First step of the HUD glanceable redesign. (slice-0117;
  ADR-0116)

## 2026-11-07 (v0.3.0)

- **Fixed: a handshake is now treated as valid only when its two halves came from the same
  connection, so the device stops uploading captures wpa-sec rejects.** The capture only checked that
  a first message (M1) and a reply (M2) were both present for the target network, not that they
  belonged to the *same* exchange: on a busy access point two devices connecting at once could leave
  one device's M1 paired with another's M2, and the clientless-PMKID feature made the mispair routine
  (our solicited M1 is addressed to a made-up station while a real client's M2 arrives). The mixed
  pair is an invalid handshake wpa-sec rejects as "no valid handshakes." The device now requires M1
  and M2 to share a station address and replay counter before it counts the capture, uploads the
  pcap, or builds the pwncrack line, so a crowded-air or solicited mispair keeps hunting for a real
  pair instead. Latent since the hunt shipped (v0.1.0); PMKID solicitation is unreleased. The PMKID
  path (crackable from M1 alone) is unaffected. (ADR-0115; carries the sibling Adversary repo's
  handshake-pairing fix)
- **Fixed: re-saving the setup form from the Maintenance dashboard no longer wipes your screen-dim
  delays.** The Maintenance `/config` editor never read the two inactivity-dim fields back on save (and
  rendered them blank), so any re-save from Maintenance silently reset screen dimming to off, even if
  you only meant to flip a toggle. Both serving surfaces (first-boot/STA-fail portal and Maintenance
  `/config`) now parse the whole form through one shared routine, so the field list cannot drift between
  them again. Latent since screen dimming shipped (v0.1.0); no effect on devices that never used
  dimming. (ADR-0114; revises ADR-0043)
- **The hunt can now recover handshakes from access points with no clients, via clientless PMKID
  solicitation.** Tick **Enable PMKID solicitation (arm)** in the setup form and, while hunting, the
  device solicits a PMKID from each PMK-caching AP it captures by injecting a blind open-auth then
  association request from a spoofed station MAC, so a crackable hash can be obtained even when nobody
  is connected to the target. It is a second, independent arm beside deauth (the four on/off
  combinations give passive / deauth / PMKID / both), **off by default**, and because it impersonates a
  station the same authorized-use rule applies as for deauth. A solicited PMKID is one more capture on
  the single upload path: it goes to wpa-sec as a pcap and to pwncrack as a `WPA*01` line, with no
  second queue or drain. The on-air armed-solicitation proof (`npm run verify:solicit`) is the
  operator's to run on attached hardware. (ADR-0110; slices 1-3)
- **pwncrack.org is now an optional second cracking backend, alongside wpa-sec.** Enter a
  **pwncrack.org API key** in the setup form and every capture is uploaded to pwncrack (as a hashcat
  `.hc22000` line re-derived on-device from the saved pcap) in addition to wpa-sec, and the hourly
  sync pulls cracked results back from both into one shared list, announcing a recovered password
  whichever backend cracked it. A capture is removed from the queue only once *every* configured
  backend has accepted it, so adding pwncrack never costs a handshake if one backend is flaky. The
  key is entirely optional and handled like the other secrets: leave it blank to keep using wpa-sec
  alone (a wpa-sec-only device is byte-for-byte unchanged), and on re-provisioning it is never echoed
  back and *"leave blank to keep"*. The live pwncrack link reuses the pinned wpa-sec TLS root and
  fails closed; its on-air proof behind Cloudflare is still pending. (ADR-0109; slices 1-5)
- **The hunt now sweeps the whole 2.4 GHz band (channels 1-13), not just 1/6/11.** An access point
  beacons on its own channel, so the former three-channel sweep silently missed every network on any other
  channel, including channels 12-13 which are standard under ETSI (most of Europe). The device now pins its
  Wi-Fi regulatory domain to the full 1-14 set and re-applies it on every Wi-Fi bring-up (the stack resets
  it to a restrictive 1-11 default each time), so it can tune to and associate on 12-13. As a consequence
  it transmits on channels 12-14 regardless of location, the operator's responsibility like arming deauth.
  (ADR-0107; carries the sibling Adversary repo's regulatory-domain fix)
- **Leave the Wi-Fi fields blank to keep your current network when re-provisioning.** The setup form
  (first-boot, STA-fail fallback, and the Maintenance `/config` editor) now treats the SSID + passphrase
  like the other stored fields: leave the network name blank to keep the current Wi-Fi, so a light-touch
  edit (flip a toggle, rotate the wpa-sec key) no longer forces you to retype your network. To change only
  the Wi-Fi password, leave the name blank and type the new passphrase. A passphrase-less network is now
  set with an explicit **Open network** checkbox, not by leaving the passphrase blank: a new network
  entered with a blank passphrase and Open unticked is refused, which closes a footgun where forgetting the
  passphrase during a quick edit silently reconfigured the uplink as open and stranded the unit on its
  setup portal. The stored SSID is never displayed (like the secrets), so nothing is leaked on the public
  setup AP. (ADR-0106; refines ADR-0037)
- **The web flasher has a favicon.** The browser tab now shows the WiFi Sapper signal glyph (cyan
  arcs rising from a magenta emitter dot) as a scalable SVG, echoing the logo and the on-device HUD,
  instead of the browser's blank-page default.

## 2026-10-31 (v0.2.0)

- **The M5Stack Atom Echo is a supported board.** A fifth target joins the lineup, headless: the
  ESP32-PICO-D4 Atom Echo (no display, no PSRAM, 4 MB flash) runs the full hunt, upload and
  cracked-sync spine with its single RGB LED and side button as the only surfaces. It is the first
  board to need **no new decision** to add, a pure recombination of capability axes already in the
  tree (headless like the CYD, internal-heap cracked manifest like the CYD, button Maintenance entry
  like the M5StickC Plus2, RGB LED like the Cardputer), and the first to prove the ADR-0082
  internal-heap manifest and the wpa-sec cracked-download seed working **together** on no-PSRAM
  classic silicon. (slice-0105; ADR-0082, ADR-0078, ADR-0074)

Internal: the Atom Echo pins `upload_speed = 115200` because its PICO-D4 USB-UART bridge drops at
esptool's 460800 write-baud switch. The web flasher gained its `atom_echo` option and factory-image
manifest, and `release.yml` a fifth packaging leg (classic-ESP32 `0x1000` dio guard, §4 #42).

## 2026-10-30 (v0.1.0)

First tagged release: the autonomous appliance and its first four boards. Curated highlights of
what shipped, grouped by theme rather than enumerated per slice.

- **Endless autonomous handshake hunt.** The device hops channels, discovers access points from
  their beacons, captures the WPA/WPA2 four-way handshake, and never stops: there is no "done" state,
  it just keeps hunting. (slices 0010-0018; ADR-0009, ADR-0011, ADR-0015)
- **Auto-upload to wpa-sec, and hourly cracked-results sync.** Each new capture is uploaded to
  wpa-sec.stanev.org, and once an hour the device fetches the account's cracked results back and
  announces any newly recovered passwords. (slices 0018, 0020; ADR-0017, ADR-0019)
- **Headless-first, runs with or without a screen.** The capture-upload-sync engine has no UI
  dependency; every surface is an event-bus subscriber. If a panel fails to initialise at boot the
  unit logs `[FATAL] display init failed` and keeps hunting fully headless rather than stalling.
  (slice-0046; ADR-0001, ADR-0021, ADR-0045)
- **Four supported boards.** M5Stack Cardputer / ADV (the reference), M5StickC Plus2, LilyGo
  T-Embed, and the ESP32-3248S035C "CYD", spanning ESP32-S3 and classic ESP32, PSRAM and no-PSRAM,
  sprite-backed and direct-to-panel displays, and a headless profile. (slices 0005, 0079, 0081, 0083,
  0085, 0087; ADR-0002, ADR-0080, ADR-0082, ADR-0084, ADR-0086)
- **Deauth is off by default and operator-armed.** The raw-TX capability ships in every binary but
  transmits nothing unless the operator explicitly arms deauth in provisioning, so a lost or misused
  unit cannot jam by default. (slices 0028, 0030; ADR-0027, ADR-0029)
- **Local and off-device surfaces.** A status LED, an on-device hunt HUD showing the network being
  sniffed with handshake-progress markers, and an optional push webhook (ntfy / Discord) that fires
  on captures and on newly cracked passwords, each notification type individually enabled. No pushed
  payload ever carries a plaintext password. (slices 0022, 0024, 0026, 0032, 0034, 0036; ADR-0023,
  ADR-0025, ADR-0033, ADR-0035)
- **Captive-portal provisioning, no secrets in the image.** A fresh device raises a `Sapper-XXXX`
  setup access point; the setup form stores WiFi credentials, the wpa-sec key and toggles to NVS, and
  renders stored state back without ever echoing a secret. (slices 0007, 0038; ADR-0006, ADR-0037)
- **Maintenance mode: a hardened dashboard of what the unit found.** A deliberate on-device gesture
  (keyboard `m` on the Cardputer, a side-button hold on button boards) reboots into a password-gated
  SoftAP that serves recovered passwords, capture depth and provisioning, then power-cycles back to
  hunting. (slices 0040, 0044, 0054, 0056, 0058; ADR-0039, ADR-0057, ADR-0078)
- **The hunt spends its airtime where it pays.** It skips already-cracked, already-submitted and
  open networks, attempts stronger signals before weaker ones, backs off access points that never
  yield a handshake, and re-verifies a known network on a bounded cadence in case its password
  rotated. (slices 0060-0073; ADR-0059, ADR-0061, ADR-0063, ADR-0065, ADR-0068, ADR-0070, ADR-0072)
- **Battery gauge and inactivity screen dimming.** Boards with a battery divider show a charge level
  on the HUD, and the screen dims then turns off on inactivity, backlight-only: the hunt never pauses
  in the dark. (slices 0092, 0094; ADR-0091, ADR-0093)
- **Product boot faces.** A resolution-aware splash and on-screen first-boot provisioning
  instructions across three panel tiers; the panel-parameter test pattern moved off the shipped boot
  face to a bench probe. (slices 0042, 0090, 0104; ADR-0041, ADR-0089)
- **Install from the browser, from tagged factory images.** A GitHub Pages web flasher (ESP Web
  Tools) flashes any board over USB from the latest tagged release, which `release.yml` packages as
  `dio`-headed factory images with SHA-256 checksums, brick-guarded per chip family. (slices 0096,
  0102; ADR-0095)

Internal: built with the [Stele](https://www.npmjs.com/package/@isonimus/stele) method:
design-first decision records (`adr/`), work-unit slices frozen at merge (`slices/`), one mutable
ledger, executable invariants enforced by a pre-commit hook and CI, and a native Unity test suite.
