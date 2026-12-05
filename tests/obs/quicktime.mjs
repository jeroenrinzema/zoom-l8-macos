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
import path from "node:path";
import { spawnSync } from "node:child_process";
import { L8CTL, OBS_APP, Obs, REPO, UID, driverStatus, ensureObsClosedIdle, installedBuild, log, quitObs, running, sh, sleep, verifyRecording } from "./cycles.mjs";

const MODE = process.argv[2];
const OUT = path.join(process.env.HOME, "Movies/zoom-l8-tests");
fs.mkdirSync(OUT, { recursive: true });
const RESULTS = path.join(REPO, "recordings/obs-results", `quicktime-${MODE}-${new Date().toISOString().replace(/[:.]/g, "-")}.json`);

function osa(script, timeout = 30000) {
  const r = spawnSync("osascript", ["-e", script], { encoding: "utf8", timeout });
  if (r.status !== 0) throw new Error(`osascript: ${(r.stderr || "timeout").trim()}`);
  return r.stdout.trim();
}

// Start a QuickTime audio recording, lossless ("Maximum" preset). QuickTime's scripting on
// macOS 26 exposes its recording devices without names, so the device is selected by making
// ours the system default input for the duration of the test (restored afterwards).
function qtStart() {
  return osa(`tell application "QuickTime Player"
  activate
  set doc to new audio recording
  set current audio compression of doc to audio compression preset "Maximum"
  start doc
  return name of current audio compression of doc
end tell`);
}

// Stop the recording and save it (QuickTime opens the result as a new front document).
function qtStopAndSave(file) {
  osa(`tell application "QuickTime Player"
  set rec to (first document whose name contains "Audio Recording")
  stop rec
end tell`);
  spawnSync("sleep", ["3"]);
  osa(`tell application "QuickTime Player"
  set doc to front document
  save doc in POSIX file "${file}"
  close doc saving no
end tell`, 120000);
  return fs.existsSync(file);
}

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
const previousDefaultInput = sh(L8CTL, ["default-input"]).stdout.trim();
if (sh(L8CTL, ["default-input", UID]).status !== 0) throw new Error("cannot make our device the default input");
result.previous_default_input = previousDefaultInput;
const step = (s) => { log(s); result.steps.push(`${new Date().toISOString()} ${s}`); };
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
    result.qt_saved = qtStopAndSave(qtFile);
    qtQuit();
    result.qt_verify = verifyRecording(qtFile);
    step(`QuickTime recording ${qtFile}: ${result.qt_verify.pass ? "PASS" : "FAIL"} duration ${result.qt_verify.duration_s}s gaps ${result.qt_verify.gaps}`);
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
      const saved = qtStopAndSave(f);
      qtQuit();
      while (running("QuickTime Player")) await sleep(200);
      const v = verifyRecording(f);
      result.qt.push({ file: f, saved, verify: v });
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
if (previousDefaultInput) sh(L8CTL, ["default-input", previousDefaultInput]);
result.driver_status = driverStatus();
fs.writeFileSync(RESULTS, JSON.stringify(result, null, 2));
log(`${MODE}: ${result.pass ? "PASS" : "FAIL"} -> ${RESULTS}`);
process.exit(result.pass ? 0 : 1);
