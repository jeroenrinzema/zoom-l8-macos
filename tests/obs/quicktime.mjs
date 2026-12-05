#!/usr/bin/env node
// Concurrent-client tests with QuickTime Player and OBS on the zoom-l8-macos driver.
//
//   node tests/obs/quicktime.mjs qt-first   QuickTime records from the driver while OBS is
//                                           quit/relaunched 3 times (each OBS cycle verified);
//                                           the QuickTime recording must have no gap.
//   node tests/obs/quicktime.mjs obs-first  OBS records while QuickTime is launched, records,
//                                           saves and quits twice; OBS's recording must have
//                                           no gap and every QuickTime file must carry audio.
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { spawnSync } from "node:child_process";
import { OBS_APP, Obs, REPO, UID, driverStatus, ensureObsClosedIdle, installedBuild, log, quitObs, running, sh, sleep, verifyRecording } from "./cycles.mjs";

const MODE = process.argv[2];
const OUT = path.join(process.env.HOME, "Movies/zoom-l8-tests");
fs.mkdirSync(OUT, { recursive: true });
const RESULTS = path.join(REPO, "recordings/obs-results", `quicktime-${MODE}-${new Date().toISOString().replace(/[:.]/g, "-")}.json`);

function osa(script, timeout = 30000) {
  const r = spawnSync("osascript", ["-e", script], { encoding: "utf8", timeout });
  if (r.status !== 0) throw new Error(`osascript: ${(r.stderr || "timeout").trim()}`);
  return r.stdout.trim();
}

// QuickTime records from the capture device saved in its preferences, not from the system
// default input, and its scripting on macOS 26 can neither select a device (devices have no
// name or id) nor set the compression preset. So the test points QuickTime's saved device
// selection at our Master device while QuickTime is closed, and restores the user's
// selection afterwards (backup in recordings/obs-state, which is not committed: the value
// can contain a device serial number).
const QT_DOMAIN = "com.apple.QuickTimePlayerX";
const QT_SELECTION_KEY = "MGCaptureDeviceSelection MGDeviceRecordingDocument";
const QT_BACKUP = path.join(REPO, "recordings/obs-state/quicktime-capture-selection.plist");

function qtPrefs() {
  const r = sh("defaults", ["export", QT_DOMAIN, "-"]);
  if (r.status !== 0) throw new Error(`cannot read QuickTime preferences: ${r.stderr.trim()}`);
  return r.stdout;
}

function qtImport(plist) {
  const tmp = path.join(os.tmpdir(), `qt-prefs-${process.pid}.plist`);
  fs.writeFileSync(tmp, plist);
  const r = sh("defaults", ["import", QT_DOMAIN, tmp]);
  fs.unlinkSync(tmp);
  if (r.status !== 0) throw new Error(`cannot write QuickTime preferences: ${r.stderr.trim()}`);
}

// Returns the user's current selection (XML of the value, or null if none was saved).
function qtSelectDevice(uid) {
  const prefs = qtPrefs();
  const cur = spawnSync("plutil", ["-extract", QT_SELECTION_KEY, "xml1", "-o", "-", "-"], { input: prefs, encoding: "utf8" });
  const previous = cur.status === 0 ? cur.stdout : null;
  if (previous && !fs.existsSync(QT_BACKUP)) {
    fs.mkdirSync(path.dirname(QT_BACKUP), { recursive: true });
    fs.writeFileSync(QT_BACKUP, previous);
  }
  const value = `<array><dict><key>MGCaptureDeviceSelectionUniqueID</key><string>${uid}</string></dict></array>`;
  const set = spawnSync("plutil", ["-replace", QT_SELECTION_KEY, "-xml", value, "-o", "-", "-"], { input: prefs, encoding: "utf8" });
  if (set.status !== 0) throw new Error(`cannot set QuickTime device: ${set.stderr.trim()}`);
  qtImport(set.stdout);
  return previous;
}

function qtRestoreDevice(previous) {
  const prefs = qtPrefs();
  const args = previous
    ? ["-replace", QT_SELECTION_KEY, "-xml", previous.replace(/^[\s\S]*?<plist[^>]*>\s*|\s*<\/plist>\s*$/g, "")]
    : ["-remove", QT_SELECTION_KEY];
  const r = spawnSync("plutil", [...args, "-o", "-", "-"], { input: prefs, encoding: "utf8" });
  if (r.status !== 0) throw new Error(`cannot restore QuickTime device: ${r.stderr.trim()}`);
  qtImport(r.stdout);
  if (fs.existsSync(QT_BACKUP)) fs.unlinkSync(QT_BACKUP);
}

// Start a QuickTime audio recording with the saved device. `new audio recording` opens the
// recording window but returns no document on macOS 26, so the window is addressed directly.
function qtStart() {
  return osa(`tell application "QuickTime Player"
  activate
  new audio recording
  delay 2
  set rec to (first document whose name contains "Audio Recording")
  try
    set current audio compression of rec to audio compression preset "Maximum"
  end try
  start rec
  return "started"
end tell`);
}

// Stop the recording and save it. QuickTime then shows the take as document "Untitled"
// (after a short "Finishing Recording" phase) and saves it as a package
// "<file>.qtpxcomposition" holding "Audio Recording.m4a". Returns that audio file's path,
// or null if it did not appear.
async function qtStopAndSave(file) {
  osa(`tell application "QuickTime Player"
  stop (first document whose name contains "Audio Recording")
end tell`);
  for (const t0 = Date.now(); ; await sleep(500)) {
    let r;
    try {
      r = osa(`tell application "QuickTime Player"
  if (count of documents) is 0 then return "none"
  set d to document 1
  if name of d contains "Audio Recording" then return "busy"
  return (duration of d) as text
end tell`);
    } catch (e) {
      r = e.message; // transient while QuickTime finishes the take
    }
    if (Number.parseFloat(r.replace(",", ".")) > 0) break;
    if (Date.now() - t0 > 60000) throw new Error(`QuickTime did not finish the recording (${r})`);
  }
  osa(`tell application "QuickTime Player"
  save document 1 in POSIX file "${file}"
  close document 1 saving no
end tell`, 120000);
  const audio = path.join(`${file}.qtpxcomposition`, "Audio Recording.m4a");
  for (const t0 = Date.now(); !fs.existsSync(audio) && Date.now() - t0 < 30000; ) await sleep(500);
  return fs.existsSync(audio) ? audio : null;
}

// QuickTime's AAC encoder ramps in during the first tens of milliseconds of a take.
const QT_VERIFY = ["--settle-ms", "100"];

function qtQuit() {
  spawnSync("osascript", ["-e", 'tell application "QuickTime Player" to quit'], { timeout: 10000 });
}

async function obsLaunchAndRecord() {
  sh("open", ["-a", OBS_APP, "--args", "--profile", "L8Test", "--collection", "L8Test", "--only-bundled-plugins",
    "--disable-updater", "--disable-missing-files-check"]);
  const obs = await Obs.connect(45000);
  for (const t0 = Date.now(); ; await sleep(100)) {
    try { await obs.call("GetInputList"); break; } catch (e) { if (!/207/.test(e.message) || Date.now() - t0 > 30000) throw e; }
  }
  await sleep(3000);
  await obs.call("StartRecord");
  return obs;
}

const result = { mode: MODE, build: installedBuild(), started: new Date().toISOString(), steps: [] };
const step = (s) => { log(s); result.steps.push(`${new Date().toISOString()} ${s}`); };
if (running("QuickTime Player")) qtQuit();
while (running("QuickTime Player")) await sleep(200);
const previousSelection = qtSelectDevice(UID);
step(`QuickTime capture device set to ${UID}`);
try {
  if (running("QuickTime Player")) qtQuit();
  await ensureObsClosedIdle();
  if (MODE === "qt-first") {
    const qtFile = path.join(OUT, `qt-first-${Date.now()}.m4a`);
    step(`QuickTime recording: ${qtStart()}`);
    await sleep(5000);
    const t0 = Date.now();
    const r = spawnSync("node", [path.join(REPO, "tests/obs/cycles.mjs"), "--cycles", "3", "--record", "15", "--with-apps", "QuickTime Player", "--label", `qt-first-obs-${Date.now()}`], { encoding: "utf8", stdio: ["ignore", "pipe", "inherit"] });
    result.obs_cycles_output = r.stdout;
    result.obs_cycles_pass = r.status === 0;
    step(`OBS cycles while QuickTime recorded: ${r.status === 0 ? "all passed" : "FAILED"} (${((Date.now() - t0) / 1000).toFixed(0)} s)`);
    await sleep(3000);
    result.qt_saved = await qtStopAndSave(qtFile);
    qtQuit();
    result.qt_verify = result.qt_saved ? verifyRecording(result.qt_saved, QT_VERIFY) : { pass: false, error: "not saved" };
    step(`QuickTime recording ${result.qt_saved}: ${result.qt_verify.pass ? "PASS" : "FAIL"} duration ${result.qt_verify.duration_s}s gaps ${result.qt_verify.gaps}`);
    result.pass = result.obs_cycles_pass && result.qt_verify.pass;
  } else if (MODE === "obs-first") {
    const obs = await obsLaunchAndRecord();
    step("OBS recording");
    result.qt = [];
    for (let i = 1; i <= 2; i++) {
      await sleep(5000);
      const f = path.join(OUT, `obs-first-qt${i}-${Date.now()}.m4a`);
      step(`QuickTime ${i} recording: ${qtStart()}`);
      await sleep(15000);
      const saved = await qtStopAndSave(f);
      qtQuit();
      while (running("QuickTime Player")) await sleep(200);
      const v = saved ? verifyRecording(saved, QT_VERIFY) : { pass: false, error: "not saved" };
      result.qt.push({ file: saved, verify: v });
      step(`QuickTime ${i}: ${v.pass ? "PASS" : "FAIL"} duration ${v.duration_s}s`);
    }
    await sleep(5000);
    const stop = await obs.call("StopRecord");
    obs.close();
    await quitObs();
    result.obs_verify = verifyRecording(stop.outputPath);
    step(`OBS recording ${stop.outputPath}: ${result.obs_verify.pass ? "PASS" : "FAIL"} duration ${result.obs_verify.duration_s}s gaps ${result.obs_verify.gaps}`);
    result.pass = result.obs_verify.pass && result.qt.every((q) => q.verify.pass);
  } else {
    console.error("usage: quicktime.mjs qt-first|obs-first");
    process.exit(2);
  }
} catch (e) {
  result.pass = false;
  result.error = e.message;
  step(`ERROR ${e.message}`);
}
if (running("QuickTime Player")) qtQuit();
while (running("QuickTime Player")) await sleep(200);
qtRestoreDevice(previousSelection);
step("QuickTime capture device selection restored");
result.driver_status = driverStatus();
fs.writeFileSync(RESULTS, JSON.stringify(result, null, 2));
log(`${MODE}: ${result.pass ? "PASS" : "FAIL"} -> ${RESULTS}`);
process.exit(result.pass ? 0 : 1);
