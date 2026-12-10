import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { mkdtempSync, readdirSync, readlinkSync, rmSync } from "node:fs";
import { createRequire } from "node:module";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { test } from "node:test";
import type { TestContext } from "node:test";
import { setImmediate as nextTurn, setTimeout as delay } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import { captureMicrophone } from "../microphone_capture.ts";
import { frameSpeechAudio } from "../speech_audio.ts";

const addon = process.env.MEILI_SPEECH_ADDON!;
const require = createRequire(import.meta.url);
const controlled = require.resolve("./fixtures/controlled_capture.cjs");
const { expectOpen } = require(controlled);
const { CaptureRequest } = require("../generated/capture_control_pb.js");
process.env.ALSA_CONFIG_PATH = fileURLToPath(
  new URL("../../../layers/l2-transport/tests/alsa_capture/capture-pcm.conf", import.meta.url),
);

function isDeviceOpen(file: string) {
  return readdirSync("/proc/self/fd").some(fd => {
    try { return readlinkSync(`/proc/self/fd/${fd}`) === file; }
    catch (error) {
      if ((error as NodeJS.ErrnoException).code === "ENOENT") return false;
      throw error;
    }
  });
}

async function waitForDeviceClose(file: string) {
  const deadline = performance.now() + 3000;
  while (isDeviceOpen(file)) {
    assert.ok(performance.now() < deadline, "ALSA must close without another consumer pull");
    await delay(5);
  }
}

function gatedInput(t: TestContext, pcm: Int16Array) {
  const directory = mkdtempSync(join(tmpdir(), "meili-node-mic-"));
  t.after(() => rmSync(directory, { recursive: true, force: true }));
  const file = join(directory, "speech.raw");
  execFileSync("mkfifo", [file]);
  // Hold EOF until the consumer releases the fixture. A separate process
  // enforces the deadline even if a regression blocks the Node event loop.
  // ALSA's file plugin reports the null slave's full read even if the FIFO
  // supplies fewer bytes. Write each 960-sample transfer atomically (1920 B).
  const writer = spawn("timeout", [
    "--kill-after=1s", "5s", "dd", "bs=1920", "iflag=fullblock", `of=${file}`, "status=none",
  ], { stdio: ["pipe", "ignore", "inherit"] });
  writer.stdin.on("error", (error: NodeJS.ErrnoException) => {
    if (error.code !== "EPIPE") throw error;
  });
  writer.stdin.write(new Uint8Array(pcm.buffer, pcm.byteOffset, pcm.byteLength));
  const release = () => writer.stdin.end();
  t.after(() => {
    writer.stdin.destroy();
    writer.kill();
  });
  return { file, release };
}

test("creating an iterator and returning before its first pull never opens the device", async () => {
  const stream = captureMicrophone("/missing/meili_capture.node", {}, new AbortController().signal);
  assert.equal(stream[Symbol.asyncIterator](), stream);
  assert.equal((await stream.return!()).done, true);
  assert.equal((await stream.next()).done, true);
});

test("an already cancelled request preserves its reason before opening the device", async () => {
  const reason = { reason: "application stopped" };
  const stream = captureMicrophone("/missing/meili_capture.node", {}, AbortSignal.abort(reason));
  await assert.rejects(stream.next(), error => error === reason);
  assert.equal((await stream.next()).done, true);
});

test("the capture capacity must be an integer between 1 and 1024", async () => {
  for (const capacityFrames of [0, -1, 1.5, 1025, 2 ** 32 + 1, Infinity, NaN]) {
    await assert.rejects(async () => {
      const stream = captureMicrophone(addon, { device: "null", capacityFrames }, new AbortController().signal);
      try { await stream.next(); }
      finally { await stream.return!(); }
    }, RangeError);
  }
});

test("ALSA file capture matches every L3 output sample and releases the file on loop break", async t => {
  const pcm = Int16Array.from({ length: 12 * 960 }, (_, i) =>
    Math.round(21_000 * Math.sin(i * 0.061) + 4_000 * Math.cos(i * 0.019)));
  const { file, release } = gatedInput(t, pcm);
  const signal = new AbortController().signal;
  async function* input() { yield pcm; }
  const reference = await Array.fromAsync(frameSpeechAudio(addon, input(), signal));
  const capture = captureMicrophone(addon, { device: `meili_input:${file}`, capacityFrames: 1024 }, signal);
  const frames: Array<(typeof reference)[number]> = [];
  let openBeforeBreak = false;
  for await (const frame of capture) {
    frames.push(frame);
    if (frames.length === 4) {
      openBeforeBreak = isDeviceOpen(file);
      release();
      break;
    }
  }
  assert.equal(frames.length, 4);
  assert.ok(openBeforeBreak, "the active ALSA file input owns a descriptor");
  assert.equal(isDeviceOpen(file), false, "break waits for ALSA close");
  assert.equal((await capture.next()).done, true);
  for (const [i, frame] of frames.entries()) {
    assert.equal(frame.sampleRateHz, 16000);
    assert.equal(frame.startSample, i * 320);
    assert.ok(frame.samples instanceof Int16Array);
    assert.equal(frame.samples.length, 320);
    assert.deepEqual(frame.samples, reference[i].samples);
  }
  const held = frames.map(frame => frame.samples);
  assert.equal(new Set(held.map(samples => samples.buffer)).size, held.length);
  held[3].fill(0);
  for (let i = 0; i < 3; i++) assert.deepEqual(held[i], reference[i].samples);
});

// LiveKit's two-participant sine test checks pitch at the receiving end. Here the
// receiver is MeiLi's TS iterator, and the source is a virtual 48 kHz ALSA input.
test("48 kHz microphone capture preserves a 60 Hz sine at 16 kHz", async t => {
  const toneHz = 60;
  const inputRate = 48_000;
  const outputRate = 16_000;
  const frameCount = 100;
  const frameSize = 320;
  // Feed extra input for libsoxr's filter delay while the device is still open.
  const input = Int16Array.from({ length: (frameCount + 10) * 960 }, (_, i) =>
    Math.round(24_000 * Math.sin(2 * Math.PI * toneHz * i / inputRate)));
  const { file, release } = gatedInput(t, input);
  const capture = captureMicrophone(addon, { device: `meili_input:${file}`, capacityFrames: 128 }, t.signal);
  const received = new Int16Array(frameCount * frameSize);
  try {
    for (let i = 0; i < frameCount; ++i) {
      const { done, value } = await capture.next();
      assert.ok(!done, `capture ended after ${i} frames`);
      assert.equal(value.sampleRateHz, outputRate);
      assert.equal(value.startSample, i * frameSize);
      assert.equal(value.samples.length, frameSize);
      received.set(value.samples, i * frameSize);
    }
  } finally {
    release();
    await capture.return();
  }

  // Count one rising crossing per cycle across frame boundaries. Two thresholds
  // keep rounding or dither near zero from counting as extra cycles.
  const crossings: number[] = [];
  let armed = false;
  for (const [index, sample] of received.entries()) {
    if (sample < -1_000) armed = true;
    if (armed && sample > 1_000) {
      crossings.push(index);
      armed = false;
    }
  }
  assert.ok(crossings.length >= 2, "not enough audible cycles to measure the captured tone");
  const measuredHz = (crossings.length - 1) * outputRate / (crossings.at(-1)! - crossings[0]);
  const detail = `measured ${measuredHz.toFixed(3)} Hz across ${frameCount} frames (${received.length} samples)`;
  t.diagnostic(detail);
  assert.ok(Math.abs(measuredHz - toneHz) <= 1, `expected ${toneHz} ± 1 Hz, ${detail}`);
  const expectedCycles = toneHz * received.length / outputRate;
  assert.ok(Math.abs(crossings.length - expectedCycles) <= 1,
    `expected a continuous tone for the full window, counted ${crossings.length} rising crossings`);
  for (let i = 1; i < crossings.length; ++i) {
    const period = crossings[i] - crossings[i - 1];
    assert.ok(Math.abs(period - outputRate / toneHz) <= 3, `irregular cycle at sample ${crossings[i]}: ${period} samples`);
  }
});

test("a scheduled abort releases an active ALSA file while its consumer is paused", async t => {
  const { file, release } = gatedInput(t, new Int16Array(12 * 960));
  const stop = new AbortController();
  const capture = captureMicrophone(addon, { device: `meili_input:${file}`, capacityFrames: 1024 }, stop.signal);
  try {
    assert.equal((await capture.next()).done, false);
    assert.ok(isDeviceOpen(file));
    const reason = new Error("stop listening");
    await nextTurn();
    stop.abort(reason);
    release();
    await waitForDeviceClose(file);
    await assert.rejects(capture.next(), error => error === reason);
    assert.equal((await capture.next()).done, true);
  } finally { release(); await capture.return!(); }
});

test("the unpaced ALSA producer closes on overflow while a reader holds its first frame", async t => {
  const { file, release } = gatedInput(t, new Int16Array(12 * 960));
  const capture = captureMicrophone(addon, { device: `meili_input:${file}`, capacityFrames: 16 },
    new AbortController().signal);
  try {
    assert.equal((await capture.next()).done, false);
    assert.ok(isDeviceOpen(file));
    // At EOF the null slave produces unpaced audio while JS stops pulling.
    release();
    await waitForDeviceClose(file);
    await nextTurn();
    await assert.rejects(capture.next(), { code: "capacity_exceeded" });
    assert.equal((await capture.next()).done, true);
  } finally { release(); await capture.return!(); }
});

test("failure to open a capture device reaches the first pending read", async () => {
  const capture = captureMicrophone(addon, { device: "meili_missing_capture" }, new AbortController().signal);
  await assert.rejects(capture.next(), { code: "adapter_failed" });
  assert.equal((await capture.next()).done, true);
});

test("return interrupts a pending pull and waits for the native close acknowledgement", { timeout: 3000 }, async () => {
  const opened = expectOpen();
  const capture = captureMicrophone(controlled, {}, new AbortController().signal);
  const read = capture.next();
  const session = await opened;
  const options = CaptureRequest.deserializeBinary(session.request).getOpen();
  assert.equal(options.getDevice(), "default");
  assert.equal(options.getCapacityFrames(), 8);
  await nextTurn();
  await assert.rejects(capture.next(), { code: "invalid_state" });
  let closed = false;
  const closing = capture.return!().then(result => { closed = true; return result; });
  assert.ok(CaptureRequest.deserializeBinary(await session.closeRequested).hasClose());
  await nextTurn();
  assert.equal(closed, false);
  session.finishClose();
  assert.equal((await closing).done, true);
  assert.equal((await read).done, true);
  assert.equal((await capture.next()).done, true);
});

test("aborting a paused consumer closes immediately and discards queued samples", { timeout: 3000 }, async () => {
  const opened = expectOpen();
  const stop = new AbortController();
  const capture = captureMicrophone(controlled, {}, stop.signal);
  const first = capture.next();
  const session = await opened;
  session.frame(new Int16Array(320));
  assert.equal((await first).value?.startSample, 0);
  assert.equal(session.releases, 1);
  session.frame(new Int16Array(320).fill(99));
  assert.equal(session.releases, 1, "a frame still buffered in JS counts against capacity");
  const reason = { interrupted: true };
  await nextTurn();
  stop.abort(reason);
  await session.closeRequested;
  session.finishClose();
  await assert.rejects(capture.next(), error => error === reason);
  assert.equal((await capture.next()).done, true);
});

test("aborting while waiting for the first native frame rejects the pending pull with the same reason", { timeout: 3000 }, async () => {
  const opened = expectOpen();
  const stop = new AbortController();
  stop.signal.addEventListener("abort", event => event.stopImmediatePropagation());
  const capture = captureMicrophone(controlled, {}, stop.signal);
  const reason = new Error("conversation interrupted");
  const rejected = assert.rejects(capture.next(), error => error === reason);
  const session = await opened;
  await nextTurn();
  stop.abort(reason);
  await session.closeRequested;
  session.finishClose();
  await rejected;
  assert.equal((await capture.next()).done, true);
});

test("explicit return after a paused capture is aborted finishes the iterator", async () => {
  const opened = expectOpen();
  const stop = new AbortController();
  const capture = captureMicrophone(controlled, {}, stop.signal);
  const read = capture.next();
  const session = await opened;
  session.frame(new Int16Array(320));
  await read;
  stop.abort(new Error("capture aborted"));
  await session.closeRequested;
  session.finishClose();
  await capture.return();
  assert.equal((await capture.next()).done, true);
});
