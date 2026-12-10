import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";
import { createWebRtcVad } from "../src/vad.ts";

const frameSamples = 320;

// TEN's webrtc_vad_cpp GTest counts detections in separate quiet, speech and
// trailing quiet regions. LiveKit's VAD tests feed a recording in chunks.
// https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/packages/example_extensions/webrtc_vad_cpp/tests/basic.cc#L120-L159
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_vad.py#L39-L78
test("WebRTC distinguishes recorded speech from silence and sustained quiet noise", async t => {
  const vad = await createWebRtcVad();
  t.after(() => vad.close());
  const bytes = await readFile(new URL("../../l4-model-interface/tests/fixtures/seven-four-two.s16le", import.meta.url));
  const pcm = Int16Array.from({ length: bytes.length / 2 }, (_, i) => bytes.readInt16LE(2 * i));
  const silence = new Int16Array(frameSamples);
  for (let i = 0; i < 50; i++) assert.equal(vad.isSpeech(silence), false);

  let seed = 17;
  const noise = new Int16Array(frameSamples);
  let noiseDetections = 0;
  for (let i = 0; i < 80; i++) {
    for (let n = 0; n < noise.length; n++) {
      seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
      noise[n] = (seed / 0x100000000 * 2 - 1) * 96;
    }
    if (vad.isSpeech(noise)) noiseDetections++;
  }
  assert.ok(noiseDetections < 5, `unexpected sustained speech in low-level noise: ${noiseDetections}/80`);

  let speechDetections = 0;
  const frames = Math.floor(pcm.length / frameSamples);
  for (let i = 0; i < frames; i++) {
    if (vad.isSpeech(pcm.subarray(i * frameSamples, (i + 1) * frameSamples))) speechDetections++;
  }
  assert.ok(speechDetections > frames / 2, `too few voiced frames in recording: ${speechDetections}/${frames}`);
  const tail = Array.from({ length: 50 }, () => vad.isSpeech(silence));
  assert.ok(tail.slice(15).every(active => !active), "speech must clear after the detector hangover");
});

test("each microphone owns independent detector state and can release it twice", async t => {
  const [first, second] = await Promise.all([createWebRtcVad(), createWebRtcVad()]);
  t.after(() => { first.close(); second.close(); });
  const tone = Int16Array.from({ length: frameSamples }, (_, i) => Math.round(12000 * Math.sin(2 * Math.PI * 400 * i / 16000)));
  assert.ok([0, 1, 2].some(() => first.isSpeech(tone)));
  assert.equal(second.isSpeech(new Int16Array(frameSamples)), false);
  first.close();
  first.close();
  assert.throws(() => first.isSpeech(tone), /closed/i);
  assert.ok([0, 1, 2].some(() => second.isSpeech(tone)));
});

test("rejects incompatible PCM and unsupported operating modes", async t => {
  const vad = await createWebRtcVad();
  t.after(() => vad.close());
  for (const samples of [new Int16Array(0), new Int16Array(319), new Int16Array(321)]) {
    assert.throws(() => vad.isSpeech(samples), RangeError);
  }
  assert.throws(() => vad.isSpeech(new Float32Array(frameSamples) as unknown as Int16Array), TypeError);
  await assert.rejects(createWebRtcVad(4 as 3), RangeError);
});
