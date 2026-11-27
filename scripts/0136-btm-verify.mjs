#!/usr/bin/env node
/**
 * scripts/0136-btm-verify.mjs — device verify for slice-0135 (ADR-0004 lane 3, ADR-0134).
 *
 * Proves on air that a SHIPPED (non-test-hooks) binary injects an 802.11v BTM Request during its
 * autonomous hunt loop when the operator armed it. The engine's BTM *policy* (the PMF-only gate, the
 * one-shot-after-delay cadence, the broadcast client-independence) is host-tested (test/test_hunt_engine,
 * slice-0135); this is the on-air half — that an armed shipped appliance actually puts the BTM Request on
 * the air while hunting a PMF-Required target.
 *
 * IMPORTANT, read this gate honestly: a txOk>0 heartbeat proves only that the shipped loop built a BTM
 * Request, the SDK accepted it, and esp_wifi_80211_tx put it on the air. It does NOT prove the frame made
 * any client roam, nor that a spoofed, unprotected BTM survives PMF on any real stack — that question is
 * unproven everywhere (adversary:ADR-0153) and is the deferred LEDGER item, not what this script asserts.
 *
 * Runs a SHIPPED binary (e.g. `m5stickc_plus2` or `cardputer`), NOT a `*_testhooks` build. Runs on a
 * workstation with the board attached, never in cloud CI (§4 invariant #5). Requires `npm install`.
 *
 * *** AUTHORIZED USE ONLY. *** An armed shipped appliance spoofs an AP steering its clients and broadcasts
 * a BSS Transition Management Request; this is visible to intrusion-detection. Arm it only where every
 * network in range is one you own or are explicitly authorized to test. This script does not enforce that
 * — you do.
 *
 * Precondition — the device must be provisioned AND BTM-armed, once, via the captive portal:
 *   1. Flash the shipped binary:  pio run -e m5stickc_plus2 -t upload
 *   2. On first boot join the "Sapper-XXXX" SoftAP, open the portal, enter your WiFi + wpa-sec key, and
 *      CHECK "Enable BTM steering (arm, experimental)". Save & reboot. The arm flag persists in NVS across
 *      a plain firmware RE-FLASH (NVS is a separate partition), so re-uploading the binary keeps it armed.
 *      Note: re-opening the portal and saving re-enters ALL fields — leaving the box unchecked then
 *      disarms it (the form renders stored state, so re-check it only if you meant to keep it on).
 *   3. Ensure an authorized AP that is PMF-REQUIRED (MFPR set — a WPA3 AP, or a WPA2 AP with "Protected
 *      Management Frames: required") is on air: BTM fires ONLY on a PMF-Required target, so a non-PMF AP
 *      yields no BTM (txOk stays 0 by design, not a failure). No associated client is needed (BTM is
 *      broadcast and client-independent, unlike QoS-Null).
 *
 * Gate: the device logs a repeating `[BTM] txOk=<N>` heartbeat with N>0, and no `[FATAL]`/`[ERROR]`.
 * txOk climbs by one per PMF-Required target lock (one BTM per lock), so it rises slower than the burst
 * arms; allow the hunt a couple of full 1-13 sweeps to reach and settle on a PMF-Required AP.
 *
 * Usage: node scripts/0136-btm-verify.mjs [/dev/ttyACM0]
 */
import { SerialPort } from 'serialport';
import { mkdirSync, writeFileSync } from 'node:fs';

const BAUD = 115200;
const ARTIFACT_DIR = 'artifacts';
const LOG_PATH = `${ARTIFACT_DIR}/0136-btm-loop-tx.txt`;
// Gate on the REPEATING txOk heartbeat (printed every 2s once armed), not a boot-once line — the S3
// USB-CDC may not reset on port-open, so a one-shot line can be missed (the slice-0028 lesson, the
// QoS-Null/solicit/deauth-loop verifies' basis too). Generous: the hunt must sweep 1-13 (discover ~4s
// each), enter a Capturing window on a PMF-Required AP, and wait out the ~4s BTM initial delay before
// txOk can climb, and only one BTM fires per lock, so allow a couple of full cycles.
const TX_TIMEOUT_MS = 120000;

const failures = [];
const fail = (message) => failures.push(message);

/** Resolve the serial port: explicit arg/env wins, else the first Espressif-looking device. */
async function resolvePort() {
  const explicit = process.argv[2] || process.env.SAPPER_PORT;
  if (explicit) return explicit;
  const ports = await SerialPort.list();
  const match = ports.find(
    (p) => /espressif/i.test(p.manufacturer ?? '') || /ttyACM|usbmodem/.test(p.path),
  );
  if (!match) throw new Error('no serial port given and none auto-detected (set $SAPPER_PORT)');
  return match.path;
}

/** A line-oriented view over the port: remembers fatal lines, every [BTM] line, and the ARMED flag. */
class Channel {
  constructor(port) {
    this.buffer = '';
    this.waiters = [];
    this.fatalLine = null;
    this.btmLines = [];
    this.sawArmed = false;
    this.portError = null;
    port.on('data', (chunk) => this.onData(chunk));
    port.on('error', (err) => this.onError(err));
  }

  remove(waiter) {
    this.waiters = this.waiters.filter((w) => w !== waiter);
  }

  onError(err) {
    this.portError = err;
    const pending = this.waiters;
    this.waiters = [];
    for (const w of pending) w.reject(err);
  }

  onData(chunk) {
    this.buffer += chunk.toString('utf8');
    let nl;
    while ((nl = this.buffer.indexOf('\n')) >= 0) {
      const line = this.buffer.slice(0, nl).replace(/\r$/, '');
      this.buffer = this.buffer.slice(nl + 1);
      this.classify(line);
      for (const w of [...this.waiters]) w.onLine(line);
    }
  }

  classify(line) {
    if (/^\[(FATAL|ERROR)\]/.test(line)) this.fatalLine = line;
    if (/^\[BTM\]/.test(line)) this.btmLines.push(line);
    if (/^\[BTM\] ARMED/.test(line)) this.sawArmed = true;
  }

  /** Resolve with the first line matching `pattern`; reject on timeout or transport error. */
  waitForLine(pattern, timeoutMs) {
    return new Promise((resolve, reject) => {
      if (this.portError) {
        reject(this.portError);
        return;
      }
      const timer = setTimeout(() => {
        this.remove(waiter);
        reject(new Error(`timed out waiting for ${pattern}`));
      }, timeoutMs);
      const waiter = {
        onLine: (line) => {
          if (!pattern.test(line)) return;
          clearTimeout(timer);
          this.remove(waiter);
          resolve(line);
        },
        reject: (err) => {
          clearTimeout(timer);
          reject(err);
        },
      };
      this.waiters.push(waiter);
    });
  }
}

async function main() {
  const path = await resolvePort();
  const port = new SerialPort({ path, baudRate: BAUD });
  await new Promise((resolve, reject) => {
    port.once('open', resolve);
    port.once('error', reject);
  });
  const channel = new Channel(port);
  mkdirSync(ARTIFACT_DIR, { recursive: true });
  console.log(`opened ${path} @ ${BAUD} — BTM-loop verify (SHIPPED binary)`);

  try {
    // The gate: a repeating heartbeat reporting at least one successful transmit. A heartbeat is only
    // emitted when armed, and txOk only climbs while Capturing a PMF-Required AP past the initial delay,
    // so a txOk>0 line proves the shipped, armed loop put a BTM Request on air. It does NOT prove any
    // client roamed — that is the deferred PMF-survival question.
    const tx = await channel
      .waitForLine(/^\[BTM\] txOk=([1-9]\d*)/, TX_TIMEOUT_MS)
      .catch((e) => {
        fail(
          `no [BTM] txOk>0 heartbeat within ${TX_TIMEOUT_MS}ms (${e.message}). Check: the device was ` +
            `provisioned with "Enable BTM steering" CHECKED (else it logs "[BTM] disarmed"); an authorized ` +
            `PMF-REQUIRED AP (WPA3, or WPA2 with protected-management-frames required) is on air so the ` +
            `hunt captures a PMF-Required target (a non-PMF AP yields no BTM by design); and watch ` +
            `\`pio device monitor\` right after reset for a boot [FATAL]. txOk stuck at 0 with a ` +
            `PMF-Required AP present means the SDK raw-TX path refused the frame.`,
        );
        return null;
      });

    if (tx) {
      console.log(`  ${tx}`);
      if (!channel.sawArmed) {
        // The heartbeat is armed-only, so txOk>0 implies armed; warn (not fail) if the boot line was
        // simply missed (S3 USB-CDC late attach) so the artifact still records a real pass.
        console.log('  note: [BTM] ARMED boot line not seen (likely missed on late port attach)');
      }
    }

    if (channel.fatalLine) fail(`device reported: ${channel.fatalLine}`);
  } finally {
    writeFileSync(LOG_PATH, `${channel.btmLines.join('\n')}\n`);
    console.log(`wrote ${LOG_PATH}`);
    port.close();
  }

  if (failures.length > 0) {
    console.error(`\nFAIL (${failures.length}):`);
    for (const f of failures) console.error(`  - ${f}`);
    process.exit(1);
  }
  console.log(`\nPASS — a SHIPPED binary injected a BTM Request during its hunt loop (the on-air TX half; PMF survival is the deferred LEDGER question); review ${LOG_PATH}.`);
}

main().catch((err) => {
  console.error(`FATAL: ${err.message}`);
  process.exit(1);
});
