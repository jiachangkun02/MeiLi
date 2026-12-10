import assert from "node:assert/strict";
import { test } from "node:test";
import { framePlaybackAudio } from "../speech_audio.ts";

const addonPath = process.env.MEILI_SPEECH_ADDON!;

test("a model stream becomes 48 kHz frames with a continuous output clock and the actual tail", async () => {
  const samples = new Int16Array(24_037).fill(5000);
  async function* model() {
    yield { samples, startSample: 0, sampleRateHz: 24000 };
  }
  const output = await Array.fromAsync(framePlaybackAudio(addonPath, model(), new AbortController().signal));
  assert.equal(output.length, 51);
  for (const [i, frame] of output.entries()) {
    assert.equal(frame.startSample, i * 960);
    assert.equal(frame.sampleRateHz, 48000);
    assert.equal(frame.samples.length, i < 50 ? 960 : 74);
  }
  assert.ok(output[25].samples.every(value => Math.abs(value - 5000) <= 2));
});

test("playback rejects detached and shared storage, including zero-length views", async () => {
  const detached = new Int16Array(320);
  detached.buffer.transfer();
  for (const samples of [detached, new Int16Array(new SharedArrayBuffer(0)), new Int16Array(new SharedArrayBuffer(640))]) {
    async function* model() { yield { samples, startSample: 0, sampleRateHz: 16000 }; }
    const output = framePlaybackAudio(addonPath, model(), new AbortController().signal);
    await assert.rejects(output.next(), { name: "TypeError" });
  }
});

test("rejects a playback discontinuity before releasing any buffered tail", async () => {
  const base = { sampleRateHz: 48000, samples: new Int16Array(100), startSample: 0 };
  for (const invalid of [
    { ...base, startSample: 101 },
    { ...base, startSample: 99 },
    { ...base, startSample: 100, sampleRateHz: 24000 },
    { ...base, startSample: 100, samples: new Int16Array() },
  ]) {
    let closed = false;
    async function* model() {
      try { yield base; yield invalid; } finally { closed = true; }
    }
    const output = framePlaybackAudio(addonPath, model(), new AbortController().signal);
    await assert.rejects(output.next(), RangeError);
    assert.equal(closed, true);
    assert.equal((await output.next()).done, true);
  }
});

test("cancelling mid-batch preserves the reason and closes the producer before another pull", async () => {
  const stop = new AbortController();
  const reason = new Error("playback interrupted");
  let closed = false;
  async function* model() {
    try {
      yield { samples: new Int16Array(1927), sampleRateHz: 48000, startSample: 0 };
      assert.fail("output pulled more audio after cancellation");
    } finally { closed = true; }
  }
  const stream = framePlaybackAudio(addonPath, model(), stop.signal);
  assert.equal((await stream.next()).value?.samples.length, 960);
  stop.abort(reason);
  await assert.rejects(stream.next(), error => error === reason);
  assert.equal(closed, true);
});

test("producer failure reaches the caller before a partial tail can be emitted", async () => {
  const failure = new Error("model output failed");
  async function* model() {
    yield { samples: new Int16Array(64), sampleRateHz: 48000, startSample: 0 };
    throw failure;
  }
  const stream = framePlaybackAudio(addonPath, model(), new AbortController().signal);
  await assert.rejects(stream.next(), error => error === failure);
});
