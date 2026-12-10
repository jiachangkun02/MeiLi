import assert from "node:assert/strict";
import { TransformStream } from "node:stream/web";
import test from "node:test";
import { streamRealtime, type PcmChunk, type RealtimeEvent } from "@meili/model-interface";
import { frameSpeechAudio } from "../../../bindings/node/speech_audio.ts";

const path = process.env.MEILI_SPEECH_ADDON;
assert.ok(path, "Set MEILI_SPEECH_ADDON to the built meili_speech.node");
const addon: string = path;

// LiveKit checks a known tone at its receiver. Here the receiver reads back
// native-resampled samples through MeiLi's public Realtime event stream.
// https://github.com/livekit/node-sdks/blob/dea970519fccb101e6802f48bc5421ad3907c6da/packages/livekit-rtc/src/tests/e2e.test.ts#L279-L405
test("Realtime echoes a native 48→16 kHz tone before input ends and delivers its short tail", { timeout: 5000 }, async t => {
  const inputRate = 48_000;
  const outputRate = 16_000;
  const toneHz = 60;
  const amplitude = 12_000;
  const pcm = Int16Array.from({ length: 48_123 }, (_, i) =>
    Math.round(amplitude * Math.sin(2 * Math.PI * toneHz * i / inputRate)));
  const resume = Promise.withResolvers<void>();
  async function* input() {
    yield pcm.subarray(0, 8192);
    await resume.promise;
    yield pcm.subarray(8192);
  }

  const provider = {
    async open() {
      const echo = new TransformStream<PcmChunk, RealtimeEvent>({
        transform(chunk, output) { output.enqueue({ type: "audio", chunk }); },
        flush(output) { output.enqueue({ type: "text", text: "input ended" }); },
      });
      return { input: echo.writable, output: echo.readable };
    },
  };
  const events = streamRealtime(provider, signal => frameSpeechAudio(addon, input(), signal), AbortSignal.timeout(4000));
  const seen: RealtimeEvent[] = [];
  try {
    for await (const event of events) {
      seen.push(event);
      if (seen.length === 1) {
        assert.equal(event.type, "audio");
        resume.resolve();
      }
    }
  } finally {
    resume.resolve();
  }

  assert.deepEqual(seen.pop(), { type: "text", text: "input ended" });
  assert.equal(seen.length, 51);
  const samples = new Int16Array(16_041);
  for (const [i, event] of seen.entries()) {
    assert.equal(event.type, "audio");
    const { sampleRateHz, startSample, samples: frame } = event.chunk;
    assert.equal(sampleRateHz, outputRate);
    assert.equal(startSample, i * 320);
    assert.equal(frame.length, i < 50 ? 320 : 41);
    samples.set(frame, startSample);
  }
  const crossings: number[] = [];
  let sumSquares = 0;
  for (let i = 0; i < samples.length; i++) {
    if (i && samples[i - 1] <= 0 && samples[i] > 0) crossings.push(i);
    sumSquares += samples[i] ** 2;
  }
  assert.ok(crossings.length >= 59 && crossings.length <= 61, `got ${crossings.length} rising crossings`);
  const pitch = (crossings.length - 1) * outputRate / (crossings.at(-1)! - crossings[0]);
  assert.ok(Math.abs(pitch - toneHz) < 1, `received ${pitch.toFixed(3)} Hz`);
  const rms = Math.sqrt(sumSquares / samples.length);
  assert.ok(Math.abs(rms - amplitude / Math.SQRT2) < 100, `received RMS ${rms.toFixed(1)}`);
  t.diagnostic(`Realtime returned ${samples.length} samples in ${seen.length} frames, ${pitch.toFixed(3)} Hz, RMS ${rms.toFixed(1)}`);
});
