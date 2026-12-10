import assert from "node:assert/strict";
import test from "node:test";
import { synthesizeSpeech, type SynthesizedAudioChunk, type TtsProvider } from "../src/tts.ts";

function pcm(startSample: number, ...samples: number[]): SynthesizedAudioChunk {
  return { sampleRateHz: 24000, startSample, samples: new Int16Array(samples) };
}

test("delivers the first PCM block on demand and preserves the final short block", async () => {
  const first = pcm(0, 100, -200, 300);
  const tail = pcm(3, -400);
  const text = "  你好。  ";
  let reads = 0;
  const inputText: string[] = [];
  const provider: TtsProvider = {
    async *synthesize(value) {
      inputText.push(value);
      ++reads;
      yield first;
      ++reads;
      yield tail;
    },
  };
  const stream = synthesizeSpeech(provider, text, new AbortController().signal);
  assert.equal(reads, 0);
  assert.deepEqual(await stream.next(), { done: false, value: first });
  assert.equal(reads, 1);
  assert.deepEqual(await stream.next(), { done: false, value: tail });
  assert.deepEqual(await stream.next(), { done: true, value: undefined });
  assert.deepEqual(inputText, [text]);
});

test("blank text fails before the provider is opened", async () => {
  let opened = false;
  const provider: TtsProvider = {
    async *synthesize() { opened = true; yield pcm(0, 42); },
  };
  const stream = synthesizeSpeech(provider, " \n ", new AbortController().signal);
  await assert.rejects(stream.next(), TypeError);
  assert.equal(opened, false);
});

test("leaving after the first block interrupts only that synthesis and closes its iterator", async () => {
  const parent = new AbortController();
  let request: AbortSignal | undefined;
  let closed = false;
  const provider: TtsProvider = {
    async *synthesize(_, signal) {
      request = signal;
      try { yield pcm(0, 15); yield pcm(1, 20); } finally { closed = true; }
    },
  };
  for await (const chunk of synthesizeSpeech(provider, "test", parent.signal)) {
    assert.equal(chunk.startSample, 0);
    break;
  }
  assert.ok(request?.aborted);
  assert.equal(closed, true);
  assert.equal(parent.signal.aborted, false);
});

test("abort rejects a stalled read with its original reason and releases the provider", { timeout: 2000 }, async () => {
  const reading = Promise.withResolvers<void>();
  const hold = Promise.withResolvers<IteratorResult<SynthesizedAudioChunk>>();
  let released = 0;
  const provider: TtsProvider = {
    synthesize() {
      return {
        [Symbol.asyncIterator]() {
          return {
            next() { reading.resolve(); return hold.promise; },
            async return() { ++released; return { done: true, value: undefined }; },
          };
        },
      };
    },
  };
  const controller = new AbortController();
  const result = synthesizeSpeech(provider, "稍等", controller.signal).next();
  await reading.promise;
  const reason = new Error("interrupted");
  controller.abort(reason);
  await assert.rejects(result, error => error === reason);
  assert.equal(released, 1);
  // The provider can settle long after the caller has observed cancellation.
  hold.resolve({ done: false, value: pcm(0, 55) });
});

test("a synchronously failing provider keeps its first error even if cleanup also fails", async () => {
  const first = new Error("synthesis failed");
  const provider: TtsProvider = {
    synthesize() {
      return {
        [Symbol.asyncIterator]() {
          return {
            next() { throw first; },
            async return() { throw new Error("connection already closed"); },
          };
        },
      };
    },
  };
  await assert.rejects(synthesizeSpeech(provider, "test", new AbortController().signal).next(), error => error === first);
});

test("an already cancelled request never calls the provider", async () => {
  const reason = new Error("skip utterance");
  let calls = 0;
  const provider: TtsProvider = {
    synthesize() { ++calls; throw new Error("unexpected synthesis"); },
  };
  const stream = synthesizeSpeech(provider, "test", AbortSignal.abort(reason));
  await assert.rejects(stream.next(), error => error === reason);
  assert.equal(calls, 0);
});

test("a provider failure after some audio is observable without replaying that audio", async () => {
  const failure = new Error("synthesis interrupted after first chunk");
  let calls = 0;
  const provider: TtsProvider = {
    async *synthesize() { ++calls; yield pcm(0, -22); throw failure; },
  };
  const stream = synthesizeSpeech(provider, "test", new AbortController().signal);
  assert.deepEqual((await stream.next()).value, pcm(0, -22));
  await assert.rejects(stream.next(), error => error === failure);
  assert.equal(calls, 1);
});

test("aborting while the consumer holds a chunk releases the provider without another pull", async () => {
  const parent = new AbortController();
  const released = Promise.withResolvers<void>();
  let pulls = 0;
  const provider: TtsProvider = {
    async *synthesize() {
      try { ++pulls; yield pcm(0, 1); ++pulls; yield pcm(1, 2); }
      finally { released.resolve(); }
    },
  };
  const stream = synthesizeSpeech(provider, "test", parent.signal);
  await stream.next();
  parent.abort();
  await released.promise;
  assert.equal(pulls, 1);
  await assert.rejects(stream.next(), e => e === parent.signal.reason);
});
