import assert from "node:assert/strict";
import test from "node:test";
import { framePlaybackAudio } from "../../../bindings/node/speech_audio.ts";
import { synthesizeSpeech, type TtsProvider } from "@meili/model-interface";

const path = process.env.MEILI_SPEECH_ADDON;
assert.ok(path, "Set MEILI_SPEECH_ADDON to the built meili_speech.node");
const addon: string = path;

test("a 24 kHz provider streams playable 48 kHz frames before the utterance ends", { timeout: 5000 }, async () => {
  const rate = 24000;
  const samples = Int16Array.from({ length: 12037 }, (_, i) =>
    Math.round(8000 * Math.sin(2 * Math.PI * 440 * i / rate)));
  const resume = Promise.withResolvers<void>();
  const provider: TtsProvider = {
    async *synthesize(text) {
      assert.equal(text, "测试播放");
      yield { samples: samples.subarray(0, 8192), startSample: 0, sampleRateHz: rate };
      await resume.promise;
      yield { samples: samples.subarray(8192), startSample: 8192, sampleRateHz: rate };
    },
  };
  const signal = AbortSignal.timeout(4000);
  const audio = synthesizeSpeech(provider, "测试播放", signal);
  const stream = framePlaybackAudio(addon, audio, signal);
  const first = await stream.next();
  resume.resolve();
  assert.ok(!first.done);
  const frames = [first.value, ...await Array.fromAsync(stream)];
  let total = 0;
  let squared = 0;
  let crossings = 0;
  let last = 0;
  for (const [i, frame] of frames.entries()) {
    assert.equal(frame.sampleRateHz, 48000);
    assert.equal(frame.startSample, total);
    assert.equal(frame.samples.length, i < 25 ? 960 : 74);
    for (const value of frame.samples) {
      if (last <= 0 && value > 0) crossings++;
      squared += value * value;
      last = value;
    }
    total += frame.samples.length;
  }
  assert.equal(total, 24074);
  assert.ok(Math.abs(crossings * 48000 / total - 440) < 3, "pitch survives playback conversion");
  assert.ok(Math.abs(Math.sqrt(squared / total) - 8000 / Math.SQRT2) < 25, "audio level survives conversion");
});

test("a failed synthesis preserves its error and discards the unplayed short tail", async () => {
  const failure = new Error("synthesizer stopped");
  const provider: TtsProvider = {
    async *synthesize() {
      yield { samples: new Int16Array(970).fill(512), startSample: 0, sampleRateHz: 48000 };
      throw failure;
    },
  };
  const signal = new AbortController().signal;
  const stream = framePlaybackAudio(addon, synthesizeSpeech(provider, "播放", signal), signal);
  const first = await stream.next();
  assert.ok(!first.done);
  assert.equal(first.value.samples.length, 960);
  assert.ok(first.value.samples.every(value => value === 512));
  await assert.rejects(stream.next(), error => error === failure);
  assert.equal((await stream.next()).done, true);
});

// TEN's Node audio-frame test checks a known byte sequence at the receiving end.
// At 48 kHz MeiLi only reframes PCM, so every signed sample must survive unchanged.
test("reframing fragmented 48 kHz synthesis preserves every sample in order", async () => {
  const expected = Int16Array.from({ length: 1973 }, (_, i) => ((i * 197) % 65536) - 32768);
  const input = expected.slice();
  const provider: TtsProvider = {
    async *synthesize() {
      yield { samples: input.subarray(0, 731), startSample: 0, sampleRateHz: 48000 };
      yield { samples: input.subarray(731), startSample: 731, sampleRateHz: 48000 };
    },
  };
  const signal = new AbortController().signal;
  const frames = await Array.fromAsync(framePlaybackAudio(addon, synthesizeSpeech(provider, "read", signal), signal));
  assert.deepEqual(frames.map(frame => frame.startSample), [0, 960, 1920]);
  for (const frame of frames) {
    assert.equal(frame.sampleRateHz, 48000);
    assert.deepEqual(frame.samples, expected.subarray(frame.startSample, frame.startSample + 960));
  }
});

// TEN Fish Audio cancels after the first audio, then checks a fresh request through EOS.
test("interrupted playback drops buffered and late audio while the next utterance starts at zero", { timeout: 5000 }, async () => {
  const waiting = Promise.withResolvers<void>();
  const deliverLate = Promise.withResolvers<void>();
  const closed = Promise.withResolvers<void>();
  let firstRequest: AbortSignal | undefined;
  const provider: TtsProvider = {
    async *synthesize(text, signal) {
      if (text === "first") {
        firstRequest = signal;
        try {
          yield { samples: new Int16Array(997).fill(-75), startSample: 0, sampleRateHz: 48000 };
          waiting.resolve(); // 960 samples played, 37 buffered in the native framer.
          await deliverLate.promise;
          yield { samples: new Int16Array(960).fill(-99), startSample: 997, sampleRateHz: 48000 };
        } finally { closed.resolve(); }
      } else {
        yield { samples: new Int16Array(963).fill(42), startSample: 0, sampleRateHz: 48000 };
      }
    },
  };
  const stop = new AbortController();
  const first = framePlaybackAudio(addon, synthesizeSpeech(provider, "first", stop.signal), stop.signal);
  assert.deepEqual((await first.next()).value?.samples, new Int16Array(960).fill(-75));
  const reason = new Error("utterance interrupted");
  const rejected = assert.rejects(first.next(), error => error === reason);
  try {
    await waiting.promise;
    stop.abort(reason);
    await rejected;
    assert.strictEqual(firstRequest?.reason, reason);

    const nextSignal = new AbortController().signal;
    const next = framePlaybackAudio(addon, synthesizeSpeech(provider, "second", nextSignal), nextSignal);
    assert.deepEqual((await next.next()).value, {
      startSample: 0, samples: new Int16Array(960).fill(42), sampleRateHz: 48000,
    });
    deliverLate.resolve();
    await closed.promise;
    assert.deepEqual(await first.next(), { done: true, value: undefined });
    assert.deepEqual((await next.next()).value, {
      startSample: 960, samples: new Int16Array(3).fill(42), sampleRateHz: 48000,
    });
    assert.equal((await next.next()).done, true);
  } finally {
    deliverLate.resolve();
  }
});
