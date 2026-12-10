import assert from "node:assert/strict";
import test from "node:test";
import { setImmediate as nextTurn } from "node:timers/promises";
import type { PcmChunk, RealtimeConversation, RealtimeEvent, RealtimeReply } from "../../l4-model-interface/src/index.ts";
import { runVoiceConversation } from "../src/conversation.ts";

const bounded = { timeout: 4_000 };
const frameSamples = 320;
const gate = () => Promise.withResolvers<void>();
type Options = Parameters<typeof runVoiceConversation>[0];

// Positive labels are speech decisions. Unique labels make lost, duplicated or
// reordered input observable even when L5 resets the per-turn sample clock.
function microphoneFrames() {
  let startSample = 0;
  return function* frames(labels: number[]): Generator<PcmChunk> {
    for (const label of labels) {
      yield { samples: new Int16Array(frameSamples).fill(label), sampleRateHz: 16000, startSample };
      startSample += frameSamples;
    }
  };
}
const silence = (frames: number) => Array<number>(frames).fill(-1);
function output(sample: number, length: number, startSample = 0): RealtimeEvent {
  return { type: "audio", chunk: { samples: new Int16Array(length).fill(sample), sampleRateHz: 24000, startSample } };
}
async function createVad() {
  return { isSpeech: (samples: Int16Array) => samples[0] > 0, close() {} };
}

// LiveKit uses playout progress for an interrupted, incomplete reply. TEN's
// guarder matches the flush acknowledgement before accepting subsequent output.
// VideoSDK Agents 1.0.30 speech_generation.py:312-325 distinguishes played from
// pushed audio. The endpoint here has accepted 2,400 samples and played only 733.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_playback.py#L561-L594
// https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/integration_tests/tts_guarder/tests/test_append_interrupt.py#L566-L600
test("speech during playback stops locally, trims the played prefix and retains speech during the acknowledgement", bounded, async t => {
  const queued = gate(), interrupting = gate(), ack = gate(), captured = gate();
  const history: number[][] = [];
  let input: number[] = [];
  let inputSamples = 0;
  let confirmed = false;
  let stops = 0;
  let opened = 0;
  const written: Array<[string, number]> = [];
  const interruptions: number[] = [];
  const events: Array<Parameters<NonNullable<Options["onEvent"]>>[0]> = [];
  const first: RealtimeReply = {
    id: "first",
    events: (async function* () {
      yield output(31, 2400);
      await interrupting.promise;
      yield output(32, 120, 2400);
      yield { type: "text", text: "stale" };
    })(),
    async interrupt(played) {
      assert.equal(stops, 1, "speaker must stop before editing remote history");
      interruptions.push(played);
      interrupting.resolve();
      await ack.promise;
      confirmed = true;
      return { status: "cancelled", audioEndMs: Math.floor(played / 24) };
    },
  };
  const second: RealtimeReply = {
    id: "second",
    events: (async function* () { yield output(63, 480); })(),
    async interrupt() { throw new Error("unexpected interruption of second reply"); },
  };
  const session: RealtimeConversation = {
    async appendAudio(chunk) {
      assert.ok(history.length === 0 || confirmed, "next input raced the outstanding history edit");
      assert.equal(chunk.startSample, inputSamples);
      inputSamples += chunk.samples.length;
      input.push(...chunk.samples);
    },
    async commit() {
      history.push(input);
      input = [];
      inputSamples = 0;
      assert.ok(history.length <= 2);
      return history.length === 1 ? first : second;
    },
    async close() {},
  };
  const words = [121, 122, 123, 124, 125, 126, 127, 128];
  const background = Array.from({ length: 12 }, (_, i) => -11 - i);
  const run = runVoiceConversation({
    createVad,
    async openSession() { opened++; return session; },
    async *microphone() {
      const frames = microphoneFrames();
      yield* frames([11, 12, 13, 14, 15, 16, ...silence(15)]);
      await queued.promise;
      yield* frames([91, 92, 93, 94, ...background]);
      await nextTurn();
      assert.equal(stops, 0, "brief positive burst interrupted the model");
      yield* frames(words);
      yield* frames(silence(15));
      captured.resolve();
    },
    createPlayback(id) {
      return {
        async write(chunk) {
          written.push([id, chunk.samples[0]]);
          if (id === "first") queued.resolve();
        },
        async drain() {},
        stop() { if (id === "first") stops++; return id === "first" ? 733 : 0; },
      };
    },
    onEvent: event => events.push(event),
  }, t.signal);
  const completed = Promise.all([run, (async () => {
    await Promise.all([captured.promise, interrupting.promise]);
    assert.deepEqual(interruptions, [733]);
    assert.equal(history.length, 1, "second turn committed before interruption acknowledgement");
    ack.resolve();
  })()]);
  try {
    await completed;
  } finally {
    queued.resolve();
    ack.resolve();
    interrupting.resolve();
  }
  assert.equal(opened, 1);
  assert.equal(history.length, 2);
  const prefix = [...background.slice(-5), ...words].flatMap(label => Array(frameSamples).fill(label));
  assert.deepEqual(history[1].slice(0, prefix.length), prefix, "pre-roll, onset and remaining speech stay contiguous");
  assert.ok(history[1].slice(prefix.length).every(sample => sample < 0));
  assert.deepEqual(written, [["first", 31], ["second", 63]]);
  assert.deepEqual(events.filter(event => event.type === "interrupted"), [
    { type: "interrupted", replyId: "first", playedSamples: 733, status: "cancelled", audioEndMs: 30 },
  ]);
  assert.ok(!events.some(event => event.type === "text" && event.text === "stale"));
});

test("brief positive bursts separated by silence never create a user turn", bounded, async t => {
  let vadClosed = 0;
  let appends = 0;
  let commits = 0;
  const events: string[] = [];
  await runVoiceConversation({
    async createVad() {
      return { ...(await createVad()), close() { vadClosed++; } };
    },
    async openSession() {
      return {
        async appendAudio() { appends++; },
        async commit() { commits++; throw new Error("false speech turn"); },
        async close() {},
      };
    },
    async *microphone() {
      yield* microphoneFrames()([...silence(20), 11, 12, 13, 14, -1, 21, 22, 23, 24, ...silence(20)]);
    },
    createPlayback() { throw new Error("unexpected playback"); },
    onEvent: event => events.push(event.type),
  }, t.signal);
  assert.equal(appends, 0);
  assert.equal(commits, 0);
  assert.deepEqual(events, []);
  assert.equal(vadClosed, 1);
});

test("speech interrupts buffered playout after generation has already completed", bounded, async t => {
  const draining = gate(), stopped = gate();
  let turn = 0;
  const cuts: number[] = [];
  const notifications: string[] = [];
  await runVoiceConversation({
    createVad,
    async openSession() {
      return {
        async appendAudio() {},
        async commit() {
          const id = String(++turn);
          return {
            id, events: (async function* () { yield output(99, 1200); })(),
            async interrupt(samples) {
              cuts.push(samples);
              return { status: "completed" as const, audioEndMs: Math.floor(samples / 24) };
            },
          };
        },
        async close() {},
      };
    },
    async *microphone() {
      const frames = microphoneFrames();
      yield* frames([1, 2, 3, 4, 5, ...silence(15)]);
      await draining.promise;
      yield* frames([71, 72, 73, 74, 75, ...silence(15)]);
    },
    createPlayback(id) {
      return {
        async write() {},
        async drain() {
          if (id === "1") {
            draining.resolve();
            await stopped.promise;
          }
        },
        stop() { stopped.resolve(); return 514; },
      };
    },
    onEvent(event) {
      if (event.type === "interrupted" || event.type === "reply_finished") {
        notifications.push(`${event.type}/${event.replyId}`);
      }
    },
  }, t.signal);
  assert.deepEqual(cuts, [514]);
  assert.deepEqual(notifications, ["interrupted/1", "reply_finished/2"]);
});

test("microphone EOF commits an active utterance with its real short tail and waits for final playout", bounded, async t => {
  const draining = gate(), finishDrain = gate();
  const received: number[] = [];
  const frames = microphoneFrames();
  const utterance = [11, 12, 13, 14, 15, 16];
  let sessionClosed = false;
  let completed = false;
  const run = runVoiceConversation({
    createVad,
    async openSession() {
      return {
        async appendAudio(chunk) {
          assert.equal(chunk.startSample, received.length);
          received.push(...chunk.samples);
        },
        async commit() {
          return {
            id: "last", events: (async function* () { yield output(55, 200); })(),
            async interrupt() { throw new Error("unexpected interruption at EOF"); },
          };
        },
        async close() { sessionClosed = true; },
      };
    },
    async *microphone() {
      yield* frames(utterance);
      yield { samples: new Int16Array(107).fill(33), startSample: utterance.length * frameSamples, sampleRateHz: 16000 };
    },
    createPlayback() {
      return {
        async write(chunk) { assert.equal(chunk.samples.length, 200); },
        async drain() { draining.resolve(); await finishDrain.promise; },
        stop() { return 0; },
      };
    },
  }, t.signal).then(() => { completed = true; });
  try {
    await Promise.race([draining.promise, run]);
    await nextTurn();
    assert.equal(completed, false, "the last reply is still playing");
    assert.deepEqual(received, [...utterance.flatMap(word => Array(frameSamples).fill(word)), ...Array(107).fill(33)]);
  } finally {
    finishDrain.resolve();
  }
  await run;
  assert.equal(sessionClosed, true);
});

test("a speaker failure stops capture and survives a later session close error", bounded, async t => {
  const idle = gate();
  const stopping = gate(), releaseDevice = gate();
  const failed = new Error("speaker disconnected");
  let captureReleased = false;
  let closed = false;
  let vadReleased = false;
  const run = runVoiceConversation({
    async createVad() {
      return {
        ...(await createVad()),
        close() { vadReleased = true; throw new Error("secondary VAD close failure"); },
      };
    },
    async openSession() {
      return {
        async appendAudio() {},
        async commit() {
          return {
            id: "broken", events: (async function* () { yield output(5, 480); })(),
            async interrupt() { throw new Error("unexpected interruption"); },
          };
        },
        async close() { closed = true; throw new Error("secondary close failure"); },
      };
    },
    async *microphone(signal) {
      try {
        yield* microphoneFrames()([1, 2, 3, 4, 5, ...silence(15)]);
        idle.resolve();
        if (!signal.aborted) await onceAborted(signal);
      } finally { captureReleased = true; }
    },
    createPlayback() {
      return {
        async write() { await idle.promise; throw failed; },
        async drain() {},
        async stop() { stopping.resolve(); await releaseDevice.promise; return 0; },
      };
    },
  }, t.signal);
  let settled = false;
  const rejected = assert.rejects(run, error => error === failed).then(() => { settled = true; });
  try {
    await stopping.promise;
    await nextTurn();
    assert.equal(closed, true);
    assert.equal(settled, false, "do not report failure while the device is still held");
  } finally {
    releaseDevice.resolve();
  }
  await rejected;
  assert.equal(captureReleased, true);
  assert.equal(closed, true);
  assert.equal(vadReleased, true);
});

function onceAborted(signal: AbortSignal): Promise<void> {
  return new Promise(resolve => signal.addEventListener("abort", () => resolve(), { once: true }));
}

test("new speech while commit awaits response creation interrupts the late reply at zero", bounded, async t => {
  const creating = gate(), releaseReply = gate(), secondStart = gate();
  const words = [211, 212, 213, 214, 215, 216];
  let current: number[] = [];
  const turns: number[][] = [];
  const played: string[] = [];
  const interrupted: number[] = [];
  let starts = 0;
  const run = runVoiceConversation({
    createVad,
    async openSession() {
      return {
        async appendAudio(chunk) { current.push(...chunk.samples); },
        async commit() {
          turns.push(current);
          current = [];
          if (turns.length === 1) {
            creating.resolve();
            await releaseReply.promise;
            return {
              id: "obsolete", events: (async function* () { yield output(11, 960); })(),
              async interrupt(playedSamples) {
                interrupted.push(playedSamples);
                return { status: "cancelled" as const, audioEndMs: 0 };
              },
            };
          }
          return {
            id: "current", events: (async function* () { yield output(17, 320); })(),
            async interrupt() { throw new Error("unexpected interruption"); },
          };
        },
        async close() {},
      };
    },
    async *microphone() {
      const frames = microphoneFrames();
      yield* frames([51, 52, 53, 54, 55, ...silence(15)]);
      await creating.promise;
      yield* frames([...words, ...silence(15)]);
    },
    createPlayback(id) {
      return {
        async write() { played.push(id); },
        async drain() {},
        stop() { return 0; },
      };
    },
    onEvent(event) {
      if (event.type === "speech_start" && ++starts === 2) secondStart.resolve();
    },
  }, t.signal);
  try {
    await Promise.race([secondStart.promise, run]);
    releaseReply.resolve();
    await run;
  } finally { releaseReply.resolve(); }
  assert.deepEqual(interrupted, [0]);
  assert.deepEqual(played, ["current"]);
  assert.equal(turns.length, 2);
  assert.deepEqual(turns[1].filter(sample => sample > 0), words.flatMap(label => Array(frameSamples).fill(label)));
});

test("external cancellation wakes an idle microphone and closes the session", bounded, async t => {
  const waiting = gate();
  const controller = new AbortController();
  const reason = new Error("application closed");
  let captureReleased = false;
  let sessionClosed = false;
  const signal = AbortSignal.any([controller.signal, t.signal]);
  const run = runVoiceConversation({
    createVad,
    async openSession() {
      return {
        async appendAudio() {}, async commit() { throw new Error("unexpected commit"); },
        async close() { sessionClosed = true; },
      };
    },
    async *microphone(request) {
      try {
        waiting.resolve();
        if (!request.aborted) await onceAborted(request);
      } finally { captureReleased = true; }
    },
    createPlayback() { throw new Error("unexpected playback"); },
  }, signal);
  const rejected = assert.rejects(run, error => error === reason);
  await waiting.promise;
  controller.abort(reason);
  await rejected;
  assert.equal(captureReleased, true);
  assert.equal(sessionClosed, true);
});
