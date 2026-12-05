#!/usr/bin/env node
// OBS restart-cycle test for the zoom-l8-macos driver.
//
//   node tests/obs/cycles.mjs [--cycles 20] [--record 30] [--label NAME] [--with-apps Spotify,Splitwave]
//
// By default QuickTime Player, Spotify and Splitwave are closed for every cycle.
// --with-apps keeps the listed apps open and running for the whole run instead (they are
// launched if needed and must still be running at every cycle).
// --cycle-apps launches the listed apps at the same moment as OBS and quits them together
// with OBS in every cycle (e.g. Spotify: its embedded Chromium also opens the L-8 at start).
//
// Each cycle: OBS is launched normally with the isolated L8Test profile/collection, the
// saved "L-8 Master" source must reopen by itself (never reselected), a fresh local
// recording is made, OBS is quit normally and must exit, and the recorded audio is
// verified with l8verify against the driver's diagnostic tones (997 Hz L, 1499 Hz R).
// The driver's own counters must show it supplied the recorded audio.
// Results: recordings/obs-results/<label>.jsonl (+ diagnostics of failed cycles).
import { execFileSync, spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";

export const REPO = path.resolve(path.dirname(new URL(import.meta.url).pathname), "../..");
export const OBS_DIR = path.join(os.homedir(), "Library/Application Support/obs-studio");
export const OBS_APP = "/Applications/OBS.app";
export const UID = "nl.jeroenrinzema.zoom-l8.master";
export const DEVICE_NAME = "Zoom L-8 Master (zoom-l8-macos)";
export const SOURCE = "L-8 Master";
export const L8CTL = path.join(REPO, "build/l8ctl");
export const VERIFY = path.join(REPO, "build/l8verify");

const args = Object.fromEntries(
  process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), []),
);
const CYCLES = Number(args.cycles ?? 20);
const RECORD_S = Number(args.record ?? 30);
const LABEL = args.label ?? `run-${new Date().toISOString().replace(/[:.]/g, "-")}`;
const WITH_APPS = (args["with-apps"] ?? "").split(",").filter(Boolean);
const CYCLE_APPS = (args["cycle-apps"] ?? "").split(",").filter(Boolean);
const CHECK_APPS = ["QuickTime Player", "Spotify", "Splitwave"];
export const OUT_DIR = path.join(REPO, "recordings/obs-results");
fs.mkdirSync(OUT_DIR, { recursive: true });
const RESULTS = path.join(OUT_DIR, `${LABEL}.jsonl`);

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
export const now = () => Number(process.hrtime.bigint() / 1000000n);
export const log = (...a) => console.log(new Date().toISOString().slice(11, 23), ...a);
const step = (n, what) => args.verbose !== undefined && log(`  cycle ${n}: ${what}`);
export const sh = (cmd, a = []) => spawnSync(cmd, a, { encoding: "utf8" });

export function running(name) {
  return sh("pgrep", ["-ix", name]).status === 0; // case-insensitive: Splitwave runs as "splitwave"
}

export function driverStatus() {
  const r = sh(L8CTL, ["status"]);
  if (r.status !== 0) return { error: (r.stderr || r.stdout).trim() };
  return Object.fromEntries(r.stdout.trim().split("\n").map((l) => l.split("=")));
}

// ---------------------------------------------------------------- obs-websocket
function wsConfig() {
  return JSON.parse(fs.readFileSync(path.join(OBS_DIR, "plugin_config/obs-websocket/config.json"), "utf8"));
}

export class Obs {
  constructor(ws) {
    this.ws = ws;
    this.pending = new Map();
    this.id = 0;
    this.listeners = [];
  }
  static async connect(timeoutMs = 30000) {
    const cfg = wsConfig();
    const deadline = now() + timeoutMs;
    while (now() < deadline) {
      try {
        return await Obs.tryConnect(cfg);
      } catch {
        await sleep(200);
      }
    }
    throw new Error("obs-websocket not reachable");
  }
  static tryConnect(cfg) {
    return new Promise((resolve, reject) => {
      const ws = new WebSocket(`ws://127.0.0.1:${cfg.server_port}`);
      const obs = new Obs(ws);
      const b64 = (s) => createHash("sha256").update(s).digest("base64");
      ws.onerror = () => reject(new Error("ws error"));
      ws.onclose = () => obs.closed = true;
      ws.onmessage = (ev) => {
        const m = JSON.parse(ev.data);
        if (m.op === 0) {
          const d = { rpcVersion: 1, eventSubscriptions: 0x3ff | (1 << 16) }; // all + InputVolumeMeters
          if (m.d.authentication) {
            const { challenge, salt } = m.d.authentication;
            d.authentication = b64(b64(cfg.server_password + salt) + challenge);
          }
          ws.send(JSON.stringify({ op: 1, d }));
        } else if (m.op === 2) resolve(obs);
        else if (m.op === 7) {
          const p = obs.pending.get(m.d.requestId);
          obs.pending.delete(m.d.requestId);
          p?.(m.d);
        } else if (m.op === 5) for (const l of obs.listeners) l(m.d);
      };
    });
  }
  call(requestType, requestData = {}) {
    const requestId = String(++this.id);
    return new Promise((resolve, reject) => {
      const t = setTimeout(() => reject(new Error(`${requestType} timed out`)), 15000);
      this.pending.set(requestId, (d) => {
        clearTimeout(t);
        if (!d.requestStatus.result) reject(new Error(`${requestType}: ${d.requestStatus.code} ${d.requestStatus.comment ?? ""}`));
        else resolve(d.responseData ?? {});
      });
      this.ws.send(JSON.stringify({ op: 6, d: { requestType, requestId, requestData } }));
    });
  }
  on(fn) {
    this.listeners.push(fn);
  }
  close() {
    try { this.ws.close(); } catch {}
  }
}

// ---------------------------------------------------------------- OBS process control
export async function ensureObsClosedIdle() {
  if (!running("OBS")) return;
  // Only take over an idle OBS: no recording, stream, virtual cam or other active output.
  const obs = await Obs.connect(5000);
  const { outputs } = await obs.call("GetOutputList");
  const active = outputs.filter((o) => o.outputActive);
  obs.close();
  if (active.length) throw new Error(`OBS is running with active outputs (${active.map((o) => o.outputName).join(", ")}); not touching it`);
  await quitObs();
}

export function screenshot(name) {
  const file = path.join(OUT_DIR, `${LABEL}-${name}.png`);
  sh("screencapture", ["-x", file]);
  return file;
}

export async function quitObs() {
  // A modal dialog (e.g. a privacy prompt) would block AppleScript; never wait on it.
  spawnSync("osascript", ["-e", 'tell application "OBS" to quit'], { timeout: 10000 });
  const t0 = now();
  while (running("OBS")) {
    if (now() - t0 > 30000) throw new Error(`OBS did not exit within 30 s after quit (screen: ${screenshot("quit-timeout")})`);
    await sleep(100);
  }
  return now() - t0;
}

function closeInterferingApps() {
  const closed = [];
  // cycle apps must start closed too (they are launched together with OBS)
  for (const app of CHECK_APPS.filter((a) => !WITH_APPS.includes(a))) {
    if (running(app)) {
      sh("osascript", ["-e", `tell application "${app}" to quit`]);
      closed.push(app);
    }
  }
  return closed;
}

export function newestLog(after) {
  const dir = path.join(OBS_DIR, "logs");
  const files = fs.readdirSync(dir).map((f) => ({ f, t: fs.statSync(path.join(dir, f)).mtimeMs })).filter((x) => x.t >= after - 2000);
  files.sort((a, b) => b.t - a.t);
  return files[0] ? path.join(dir, files[0].f) : null;
}

export function analyseLog(file) {
  if (!file) return { log: null };
  const text = fs.readFileSync(file, "utf8");
  const lines = text.split("\n");
  const coreaudio = lines.filter((l) => /coreaudio/i.test(l));
  return {
    log: path.basename(file),
    device_initialized: coreaudio.some((l) => l.includes(`Device '${DEVICE_NAME}'`) && l.includes("initialized")),
    other_devices_initialized: coreaudio.filter((l) => /Device '.*' \[.*\] initialized/.test(l) && !l.includes(DEVICE_NAME)),
    coreaudio_errors: coreaudio.filter((l) => /fail|error|disconnect|waiting/i.test(l)).slice(0, 20),
    sources_loaded: lines.filter((l) => /- source: '/.test(l)).map((l) => l.replace(/^\S+\s+/, "").trim()),
  };
}

// ---------------------------------------------------------------- one cycle
async function cycle(n) {
  const r = { cycle: n, label: LABEL, started: new Date().toISOString(), manual_intervention: "none" };
  r.closed_apps = closeInterferingApps();
  if (r.closed_apps.length) await sleep(2000);
  // cycle apps were quit at the end of the previous cycle; make sure they are gone
  for (const app of CYCLE_APPS) {
    for (const t0 = now(); running(app) && now() - t0 < 15000; ) await sleep(200);
  }
  r.interfering_apps_running = CHECK_APPS.filter((a) => !WITH_APPS.includes(a)).filter(running);
  r.required_apps_missing = WITH_APPS.filter((a) => !running(a));
  const before = driverStatus();
  r.driver_before = { usb_streaming: before.usb_streaming, sessions: before.sessions, losses: before.losses };

  const tLaunch = now();
  const launchMs = Date.now();
  for (const app of CYCLE_APPS) sh("open", ["-g", "-a", app]); // same moment as OBS
  sh("open", ["-a", OBS_APP, "--args", "--profile", "L8Test", "--collection", "L8Test", "--only-bundled-plugins",
    "--disable-updater", "--disable-missing-files-check"]);
  const obs = await Obs.connect(45000);
  step(n, "connected");
  r.ms_to_websocket = now() - tLaunch;
  // obs-websocket answers 207 "not ready" until OBS has loaded the profile and collection
  for (const t0 = now(); ; await sleep(100)) {
    try {
      await obs.call("GetInputList");
      break;
    } catch (e) {
      if (!/207/.test(e.message) || now() - t0 > 30000) throw e;
    }
  }
  r.ms_to_ready = now() - tLaunch;
  step(n, "ready");

  // first audio: first meter peak above -40 dBFS on the source
  let firstAudio = null;
  obs.on((ev) => {
    if (firstAudio === null && ev.eventType === "InputVolumeMeters") {
      const m = ev.eventData.inputs.find((i) => i.inputName === SOURCE);
      if (m && m.inputLevelsMul.some((ch) => ch[1] > 0.01)) firstAudio = now() - tLaunch;
    }
  });
  const { inputs } = await obs.call("GetInputList");
  r.inputs = inputs.map((i) => `${i.inputName} (${i.inputKind})`);
  const settings = await obs.call("GetInputSettings", { inputName: SOURCE });
  r.source_device_id = settings.inputSettings.device_id;
  const prof = await obs.call("GetProfileList");
  const coll = await obs.call("GetSceneCollectionList");
  r.profile = prof.currentProfileName;
  r.collection = coll.currentSceneCollectionName;
  step(n, "source/profile checked; waiting for audio");
  const deadline = now() + 20000;
  while (firstAudio === null && now() < deadline) await sleep(50);
  r.ms_to_first_audio = firstAudio;
  step(n, "first audio check done");

  const st0 = driverStatus();
  await obs.call("StartRecord");
  step(n, "recording");
  const tRec = now();
  await sleep(RECORD_S * 1000);
  const stop = await obs.call("StopRecord");
  r.record_wall_s = (now() - tRec) / 1000;
  r.recording = stop.outputPath;
  step(n, "recording stopped");
  const st1 = driverStatus();
  r.driver_frames_read_during = Number(st1.frames_read) - Number(st0.frames_read);
  r.driver_missing_frames_during =
    Number(st1.frames_missing_future) + Number(st1.frames_missing_past) + Number(st1.frames_missing_gap) -
    (Number(st0.frames_missing_future) + Number(st0.frames_missing_past) + Number(st0.frames_missing_gap));
  r.driver_losses_during = Number(st1.losses) - Number(st0.losses);
  r.driver_clock_resyncs_during = Number(st1.clock_resyncs) - Number(st0.clock_resyncs);
  // HAL input-time jumps (skips/repeats) per client; absent on builds before the counters existed
  if (st1.io_skips !== undefined) {
    r.driver_io_skips_during = Number(st1.io_skips) - Number(st0.io_skips);
    r.driver_io_repeats_during = Number(st1.io_repeats) - Number(st0.io_repeats);
    r.driver_io_last_jump = { frames: Number(st1.io_last_jump_frames), age_s: Number(st1.io_last_jump_age_s) };
    r.driver_io_min_margin_frames = Number(st1.io_min_margin_frames);
  }
  r.driver_clock = { err_ms: Number(st1.clock_err_ms), max_err_ms: Number(st1.clock_max_err_ms), lead_ms: Number(st1.clock_lead_ms) };
  obs.close();
  await sleep(500);
  for (const app of CYCLE_APPS) {
    r.cycle_apps_seen_running = (r.cycle_apps_seen_running ?? []).concat(running(app) ? [app] : []);
    spawnSync("osascript", ["-e", `tell application "${app}" to quit`], { timeout: 10000 });
  }
  r.ms_quit_to_exit = await quitObs();
  step(n, "OBS exited");
  r.obs_log = analyseLog(newestLog(launchMs));
  step(n, "log analysed");

  // verify the recorded audio
  const wav = r.recording.replace(/\.\w+$/, ".wav");
  const ff = sh("ffmpeg", ["-hide_banner", "-loglevel", "error", "-y", "-i", r.recording, "-map", "0:a:0", "-c:a", "pcm_s32le", wav]);
  if (ff.status !== 0) {
    r.verify = { error: ff.stderr.trim() };
  } else {
    const v = sh(VERIFY, [wav, "--tone", "0:997", "--tone", "1:1499", "--min-dbfs", "-60"]);
    const out = v.stdout;
    const num = (re) => (out.match(re) || [])[1];
    r.verify = {
      pass: v.status === 0,
      duration_s: Number(num(/duration_s=([\d.]+)/)),
      first_tone_s: Number(num(/first_tone_s=([\d.]+)/)),
      discontinuities: (out.match(/discontinuities=(\d+)/g) || []).map((s) => Number(s.split("=")[1])),
      gaps: (out.match(/gaps=(\d+)/g) || []).map((s) => Number(s.split("=")[1])),
      freq_error_ppm: (out.match(/freq_error_ppm=([+-][\d.]+)/g) || []).map((s) => Number(s.split("=")[1])),
      levels: (out.match(/median_amp=(-?[\d.]+)/g) || []).map((s) => Number(s.split("=")[1])),
      failures: out.split("\n").filter((l) => l.startsWith("FAIL")),
    };
    if (r.verify.pass) fs.unlinkSync(wav);
    else fs.writeFileSync(wav.replace(/\.wav$/, ".verify.txt"), out);
  }
  r.streams = streamDurations(r.recording);
  if (r.streams.audio_s && r.streams.video_s) r.streams.audio_minus_video_ms = Math.round((r.streams.audio_s - r.streams.video_s) * 1e6) / 1e3;
  if (r.streams.audio_s && r.record_wall_s) r.streams.audio_minus_wall_ms = Math.round((r.streams.audio_s - r.record_wall_s) * 1e6) / 1e3;

  // pass criteria
  const problems = [];
  if (r.source_device_id !== UID) problems.push(`source device_id is ${r.source_device_id}`);
  if (r.profile !== "L8Test" || r.collection !== "L8Test") problems.push("wrong profile/collection");
  if (r.inputs.length !== 1) problems.push(`unexpected inputs: ${r.inputs.join(", ")}`);
  if (r.ms_to_first_audio === null) problems.push("no audio on the source meter within 20 s");
  if (!r.obs_log.device_initialized) problems.push("OBS log does not show our device initialised");
  if (r.obs_log.other_devices_initialized?.length) problems.push("OBS initialised another audio device");
  if (r.interfering_apps_running.length) problems.push(`apps running: ${r.interfering_apps_running}`);
  if (r.required_apps_missing.length) problems.push(`apps not running: ${r.required_apps_missing}`);
  for (const app of CYCLE_APPS)
    if (!(r.cycle_apps_seen_running ?? []).includes(app)) problems.push(`${app} was not running during the cycle`);
  if (!r.verify?.pass) problems.push("recorded audio failed verification");
  if (Math.abs((r.verify?.duration_s ?? 0) - RECORD_S) > 1.5) problems.push(`recording duration ${r.verify?.duration_s}`);
  if (r.driver_frames_read_during < (RECORD_S - 1) * 48000) problems.push(`driver supplied only ${r.driver_frames_read_during} frames`);
  if (r.driver_missing_frames_during > 0) problems.push(`driver returned ${r.driver_missing_frames_during} missing frames`);
  if (r.driver_io_skips_during > 0 || r.driver_io_repeats_during > 0)
    problems.push(`HAL input time jumped during the recording (${r.driver_io_skips_during} skips, ${r.driver_io_repeats_during} repeats, last ${r.driver_io_last_jump.frames} frames)`);
  if (r.driver_clock_resyncs_during > 0) problems.push(`driver clock resynced ${r.driver_clock_resyncs_during}x during the recording`);
  if (r.driver_losses_during > 0) problems.push(`driver lost USB ${r.driver_losses_during}x during the recording`);
  r.problems = problems;
  r.pass = problems.length === 0;
  if (!r.pass && r.obs_log.log) fs.copyFileSync(path.join(OBS_DIR, "logs", r.obs_log.log), path.join(OUT_DIR, `${LABEL}-cycle${n}-${r.obs_log.log}`));
  return r;
}

// ---------------------------------------------------------------- main
export function installedBuild() {
  try {
    return execFileSync("defaults", ["read", "/Library/Audio/Plug-Ins/HAL/ZoomL8.driver/Contents/Info", "CFBundleShortVersionString"], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] }).trim();
  } catch {
    return "not installed";
  }
}

// Duration of the first audio and video stream of a recording (Matroska keeps these as
// per-stream DURATION tags), for audio/video drift checks.
export function streamDurations(file) {
  const p = sh("ffprobe", ["-v", "error", "-show_entries", "stream=codec_type,duration:stream_tags=DURATION", "-of", "json", file]);
  const out = {};
  if (p.status !== 0) return { error: p.stderr.trim() };
  for (const s of JSON.parse(p.stdout).streams ?? []) {
    const key = `${s.codec_type}_s`;
    if (out[key] !== undefined) continue;
    let d = Number(s.duration);
    const tag = s.tags?.DURATION;
    if (!Number.isFinite(d) && tag) {
      const [h, m, sec] = tag.split(":");
      d = Number(h) * 3600 + Number(m) * 60 + Number(sec);
    }
    if (Number.isFinite(d)) out[key] = d;
  }
  return out;
}

// Extract the first audio track of an OBS/QuickTime recording and verify the test tones.
export function verifyRecording(file, extra = []) {
  const wav = file.replace(/\.\w+$/, ".verify.wav");
  const ff = sh("ffmpeg", ["-hide_banner", "-loglevel", "error", "-y", "-i", file, "-map", "0:a:0", "-c:a", "pcm_s32le", wav]);
  if (ff.status !== 0) return { pass: false, error: ff.stderr.trim() };
  const v = sh(VERIFY, [wav, "--tone", "0:997", "--tone", "1:1499", "--min-dbfs", "-60", ...extra]);
  const out = v.stdout;
  const num = (re) => (out.match(re) || [])[1];
  const r = {
    pass: v.status === 0,
    duration_s: Number(num(/duration_s=([\d.]+)/)),
    first_tone_s: Number(num(/first_tone_s=([\d.]+)/)),
    gaps: (out.match(/gaps=(\d+)/g) || []).map((x) => Number(x.split("=")[1])),
    discontinuities: (out.match(/discontinuities=(\d+)/g) || []).map((x) => Number(x.split("=")[1])),
    failures: out.split("\n").filter((l) => l.startsWith("FAIL")),
  };
  if (r.pass) fs.unlinkSync(wav);
  else fs.writeFileSync(wav.replace(/\.wav$/, ".txt"), out);
  return r;
}

const isMain = process.argv[1] && path.resolve(process.argv[1]) === new URL(import.meta.url).pathname;
if (isMain) await main();

async function main() {
const build = (() => {
  try {
    return execFileSync("defaults", ["read", "/Library/Audio/Plug-Ins/HAL/ZoomL8.driver/Contents/Info", "CFBundleShortVersionString"], { encoding: "utf8", stdio: ["ignore", "pipe", "ignore"] }).trim();
  } catch {
    return "not installed";
  }
})();
log(`driver build ${build}; ${CYCLES} cycles of ${RECORD_S} s; results ${RESULTS}`);
await ensureObsClosedIdle();
for (const app of WITH_APPS) {
  if (!running(app)) {
    sh("open", ["-g", "-a", app]); // launch in the background, without playing anything
    const t0 = now();
    while (!running(app) && now() - t0 < 30000) await sleep(200);
  }
  log(`${app} running: ${running(app)}`);
}
if (WITH_APPS.length) await sleep(5000); // let them finish starting (device enumeration etc.)
let passed = 0;
for (let n = 1; n <= CYCLES; n++) {
  let r;
  try {
    r = await cycle(n);
  } catch (e) {
    r = { cycle: n, label: LABEL, pass: false, problems: [`exception: ${e.message}`], screen: screenshot(`cycle${n}-exception`) };
    try { await quitObs(); } catch {}
  }
  r.driver_build = build;
  r.with_apps = WITH_APPS;
  r.cycle_apps = CYCLE_APPS;
  fs.appendFileSync(RESULTS, JSON.stringify(r) + "\n");
  if (r.pass) passed++;
  log(`cycle ${n}: ${r.pass ? "PASS" : "FAIL"} first_audio=${r.ms_to_first_audio}ms quit=${r.ms_quit_to_exit}ms ` +
    `dur=${r.verify?.duration_s}s ${r.problems?.join("; ") ?? ""}`);
  await sleep(2000);
}
log(`${passed}/${CYCLES} cycles passed (build ${build})`);
process.exit(passed === CYCLES ? 0 : 1);
}
