import assert from "node:assert/strict";
import { ReadableStream, WritableStream, type ReadableStreamDefaultController } from "node:stream/web";
import test from "node:test";
import { setImmediate as nextTurn } from "node:timers/promises";
import {
  streamRealtime,
  type PcmChunk, type RealtimeConnection, type RealtimeEvent, type RealtimeProvider,
} from "@meili/model-interface";

function tone(startSample: number, length: number): PcmChunk {
  return {
    startSample, sampleRateHz: 16000,
    samples: Int16Array.from({ length }, (_, i) =>
      Math.round(16000 * Math.sin(2 * Math.PI * 440 * (startSample + i) / 16000))),
  };
}

// LiveKit's test_push_audio sends a 440 Hz tone. Here the local duplex peer also
// echoes it, so the consumer can check the exact samples, clock and event order.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L188-L216
test("audio comes back while capture is open and a final response follows input EOF", { timeout: 2000 }, async () => {
  const resumeInput = Promise.withResolvers<void>();
  let output!: ReadableStreamDefaultController<RealtimeEvent>;
  const provider: RealtimeProvider = {
    async open() {
      return {
        output: new ReadableStream({ start(controller) { output = controller; } }),
        input: new WritableStream({
          write(chunk) {
            output.enqueue({ type: "audio", chunk });
          },
          close() {
            output.enqueue({ type: "text", text: "complete" });
            output.close();
          },
        }),
      };
    },
  };
  const stream = streamRealtime(provider, async function* () {
    yield tone(0, 320);
    await resumeInput.promise;
    yield tone(320, 127);
  }, new AbortController().signal);
  assert.deepEqual(await stream.next(), { done: false, value: { type: "audio", chunk: tone(0, 320) } });
  resumeInput.resolve();
  assert.deepEqual(await stream.next(), { done: false, value: { type: "audio", chunk: tone(320, 127) } });
  assert.deepEqual(await stream.next(), { done: false, value: { type: "text", text: "complete" } });
  assert.deepEqual(await stream.next(), { done: true, value: undefined });
});

test("a pending input write applies backpressure to the capture source", { timeout: 2000 }, async () => {
  const writing = Promise.withResolvers<void>();
  const accept = Promise.withResolvers<void>();
  const produced: number[] = [];
  const received: number[] = [];
  let peer!: ReadableStreamDefaultController<RealtimeEvent>;
  const provider: RealtimeProvider = {
    async open() {
      return {
        output: new ReadableStream({ start(controller) { peer = controller; } }),
        input: new WritableStream({
          async write(chunk) {
            received.push(chunk.startSample);
            if (chunk.startSample === 0) {
              writing.resolve();
              await accept.promise;
            }
          },
          close() { peer.close(); },
        }),
      };
    },
  };
  const reading = streamRealtime(provider, async function* () {
    for (const start of [0, 320]) {
      produced.push(start);
      yield tone(start, 320);
    }
  }, new AbortController().signal).next();
  await writing.promise;
  await nextTurn();
  try {
    assert.deepEqual(produced, [0]);
  } finally {
    accept.resolve();
  }
  assert.equal((await reading).done, true);
  assert.deepEqual(received, [0, 320]);
});

// A microphone waiting for device data can only finish a pending read when its
// per-call signal fires. Observe the release from inside the source itself.
function idleMicrophone() {
  const reading = Promise.withResolvers<void>();
  const released = Promise.withResolvers<void>();
  async function* audio(signal: AbortSignal): AsyncGenerator<PcmChunk> {
    try {
      reading.resolve();
      if (!signal.aborted) {
        await new Promise<void>(resolve => signal.addEventListener("abort", () => resolve(), { once: true }));
      }
    } finally {
      released.resolve();
    }
  }
  return { audio, reading: reading.promise, released: released.promise };
}

function controlledPeer() {
  let peer!: ReadableStreamDefaultController<RealtimeEvent>;
  const connection: RealtimeConnection = {
    input: new WritableStream(),
    output: new ReadableStream({ start(controller) { peer = controller; } }),
  };
  const provider: RealtimeProvider = { async open() { return connection; } };
  return { provider, connection, peer };
}

test("clean output EOF stops capture while the caller holds the final event", { timeout: 2000 }, async () => {
  const capture = idleMicrophone();
  let stopped = false;
  void capture.released.then(() => { stopped = true; });
  const { provider, connection, peer } = controlledPeer();
  const stream = streamRealtime(provider, capture.audio, new AbortController().signal);
  try {
    const pending = stream.next();
    await capture.reading;
    peer.enqueue({ type: "text", text: "final" });
    peer.close();
    assert.deepEqual(await pending, { done: false, value: { type: "text", text: "final" } });
    // Give close observers a turn while the consumer is still paused at yield.
    await nextTurn();
    assert.equal(stopped, true, "capture remained open after the peer finished");
    assert.deepEqual([connection.input.locked, connection.output.locked], [false, false]);
    assert.deepEqual(await stream.next(), { done: true, value: undefined });
  } finally {
    await stream.return();
  }
});

test("aborting while the consumer holds a reply releases both stream locks", { timeout: 2000 }, async () => {
  const capture = idleMicrophone();
  const parent = new AbortController();
  const { provider, connection, peer } = controlledPeer();
  const stream = streamRealtime(provider, capture.audio, parent.signal);
  const pending = stream.next();
  await capture.reading;
  peer.enqueue({ type: "text", text: "still streaming" });
  assert.equal((await pending).done, false);
  const reason = new Error("caller closed");
  parent.abort(reason);
  await capture.released;
  assert.deepEqual([connection.input.locked, connection.output.locked], [false, false]);
  await assert.rejects(stream.next(), error => error === reason);
});

test("external abort rejects a pending reply with its reason and releases the idle microphone", { timeout: 2000 }, async () => {
  const capture = idleMicrophone();
  const parent = new AbortController();
  let connectionSignal!: AbortSignal;
  const cancelled = Promise.withResolvers<unknown>();
  const provider: RealtimeProvider = {
    async open(signal) {
      connectionSignal = signal;
      return {
        input: new WritableStream(),
        output: new ReadableStream({ cancel(reason) { cancelled.resolve(reason); } }),
      };
    },
  };
  const pending = streamRealtime(provider, capture.audio, parent.signal).next();
  await capture.reading;
  const reason = new Error("caller stopped listening");
  parent.abort(reason);
  await assert.rejects(pending, error => error === reason);
  await capture.released;
  assert.equal(connectionSignal.reason, reason);
  assert.equal(await cancelled.promise, reason);
});

test("capture failure after a reply rejects the next read with the source error", { timeout: 2000 }, async () => {
  const failCapture = Promise.withResolvers<void>();
  const failure = new Error("device disconnected");
  const provider: RealtimeProvider = {
    async open() {
      return {
        input: new WritableStream(),
        output: new ReadableStream({ start(controller) { controller.enqueue({ type: "text", text: "listening" }); } }),
      };
    },
  };
  const stream = streamRealtime(provider, async function* () {
    yield tone(0, 160);
    await failCapture.promise;
    throw failure;
  }, new AbortController().signal);
  assert.deepEqual((await stream.next()).value, { type: "text", text: "listening" });
  const pending = stream.next();
  failCapture.resolve();
  await assert.rejects(pending, error => error === failure);
});

test("capture can reject with undefined and the caller receives that exact rejection", { timeout: 2000 }, async () => {
  const { provider } = controlledPeer();
  const stream = streamRealtime(provider, async function* () { throw undefined; }, new AbortController().signal);
  await stream.next().then(
    () => assert.fail("expected capture failure"),
    reason => assert.equal(reason, undefined),
  );
});

test("an output disconnect rejects the read and interrupts the pending input", { timeout: 2000 }, async () => {
  const capture = idleMicrophone();
  const { provider, peer } = controlledPeer();
  const pending = streamRealtime(provider, capture.audio, new AbortController().signal).next();
  await capture.reading;
  const failure = new Error("transport disconnected");
  peer.error(failure);
  await assert.rejects(pending, error => error === failure);
  await capture.released;
});

test("a refused input write propagates the sink error while the output is silent", { timeout: 2000 }, async () => {
  const refused = new Error("provider rejected audio");
  const provider: RealtimeProvider = {
    async open() {
      return {
        input: new WritableStream({ write() { throw refused; } }),
        output: new ReadableStream(),
      };
    },
  };
  const stream = streamRealtime(provider, async function* () { yield tone(0, 160); }, new AbortController().signal);
  await assert.rejects(stream.next(), error => error === refused);
});

test("invalid microphone PCM is rejected before it reaches the provider", { timeout: 2000 }, async t => {
  const cases = [
    { name: "sample offset gap", chunk: tone(161, 80) },
    { name: "empty samples", chunk: tone(160, 0) },
    { name: "wrong sample rate", chunk: { ...tone(160, 80), sampleRateHz: 48000 } },
    { name: "wrong sample format", chunk: { ...tone(160, 80), samples: new Float32Array(80) } },
  ];
  for (const { name, chunk } of cases) {
    await t.test(name, async () => {
      const accepted: PcmChunk[] = [];
      const provider: RealtimeProvider = {
        async open() {
          return {
            input: new WritableStream({ write(value) { accepted.push(value); } }),
            output: new ReadableStream(),
          };
        },
      };
      const stream = streamRealtime(provider, async function* () {
        yield tone(0, 160);
        // The public package can be called from untyped JavaScript.
        yield chunk as PcmChunk;
      }, new AbortController().signal);
      await assert.rejects(stream.next(), TypeError);
      assert.deepEqual(accepted, [tone(0, 160)]);
    });
  }
});

test("an already cancelled session opens neither provider nor microphone", { timeout: 2000 }, async () => {
  const reason = new Error("call ended");
  let opens = 0;
  const provider: RealtimeProvider = {
    async open() { ++opens; throw new Error("unexpected open"); },
  };
  const stream = streamRealtime(provider, () => { ++opens; throw new Error("unexpected capture"); }, AbortSignal.abort(reason));
  await assert.rejects(stream.next(), error => error === reason);
  assert.equal(opens, 0);
});

// TEN interrupts a blocked WebSocket handshake. Here the delayed provider even
// returns usable streams after cancellation; neither resource may leak.
// https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/fish_audio_tts_python/tests/test_client_cancel.py#L137-L160
test("abort during open rejects immediately and releases streams delivered by a late handshake", { timeout: 2000 }, async () => {
  const opening = Promise.withResolvers<void>();
  const finishHandshake = Promise.withResolvers<void>();
  const inputAborted = Promise.withResolvers<unknown>();
  const outputCancelled = Promise.withResolvers<unknown>();
  let captures = 0;
  const provider: RealtimeProvider = {
    async open() {
      opening.resolve();
      await finishHandshake.promise;
      return {
        input: new WritableStream({ abort(reason) { inputAborted.resolve(reason); } }),
        output: new ReadableStream({ cancel(reason) { outputCancelled.resolve(reason); } }),
      };
    },
  };
  const parent = new AbortController();
  const pending = streamRealtime(provider, () => { ++captures; throw new Error("unexpected capture"); }, parent.signal).next();
  await opening.promise;
  const reason = new Error("caller left during handshake");
  parent.abort(reason);
  await assert.rejects(pending, error => error === reason);
  finishHandshake.resolve();
  assert.equal(await inputAborted.promise, reason);
  assert.equal(await outputCancelled.promise, reason);
  assert.equal(captures, 0);
});

// VideoSDK's Python RTC dependency stops one media consumer and keeps reading
// from the other. Reuse that isolation check across two active model sessions.
// https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_contrib_media.py#L190-L224
test("leaving one session releases its resources while a second session can finish its reply", { timeout: 2000 }, async () => {
  const parent = new AbortController();
  const a = idleMicrophone();
  const b = idleMicrophone();
  const sessions: Array<{ signal: AbortSignal; peer: ReadableStreamDefaultController<RealtimeEvent> }> = [];
  const provider: RealtimeProvider = {
    async open(signal) {
      return {
        input: new WritableStream(),
        output: new ReadableStream({
          start(peer) {
            sessions.push({ signal, peer });
            peer.enqueue({ type: "text", text: `session ${sessions.length}` });
          },
        }),
      };
    },
  };
  const first = streamRealtime(provider, a.audio, parent.signal);
  const second = streamRealtime(provider, b.audio, parent.signal);
  assert.deepEqual((await first.next()).value, { type: "text", text: "session 1" });
  assert.deepEqual((await second.next()).value, { type: "text", text: "session 2" });
  await Promise.all([a.reading, b.reading]);
  await first.return();
  await a.released;
  assert.equal(sessions[0].signal.aborted, true);
  assert.equal(parent.signal.aborted, false);
  assert.equal(sessions[1].signal.aborted, false);
  const reply = { startSample: 0, sampleRateHz: 24000, samples: Int16Array.of(18, -4) };
  sessions[1].peer.enqueue({ type: "audio", chunk: reply });
  sessions[1].peer.close();
  assert.deepEqual((await second.next()).value, { type: "audio", chunk: reply });
  assert.equal((await second.next()).done, true);
  await b.released;
});
