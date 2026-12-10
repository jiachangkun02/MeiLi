import assert from "node:assert/strict";
import { once } from "node:events";
import { test, type TestContext } from "node:test";
import { WebSocketServer, type WebSocket as Peer } from "ws";
import { runInNewContext } from "node:vm";
import { AsrError, type PcmChunk } from "../src/asr.ts";
import { VoskAsrProvider } from "../src/vosk.ts";

const options = { timeout: 5000 };
const eof = '{"eof" : 1}';

async function serve(t: TestContext, onConnection: (socket: Peer) => void) {
  const server = new WebSocketServer({ host: "127.0.0.1", port: 0 });
  t.after(async () => {
    for (const socket of server.clients) socket.terminate();
    await new Promise<void>((resolve) => server.close(() => resolve()));
  });
  server.on("connection", onConnection);
  await once(server, "listening");
  const address = server.address();
  assert.ok(address && typeof address === "object");
  return new VoskAsrProvider(`ws://127.0.0.1:${address.port}`);
}

async function* audio(...frames: Int16Array[]): AsyncGenerator<PcmChunk> {
  let startSample = 0;
  for (const samples of frames) {
    yield { samples, startSample, sampleRateHz: 16000 };
    startSample += samples.length;
  }
}

// LiveKit Agents test_plugin_gradium_stt.py exercises pending text at EOS. VideoSDK
// Agents 1.0.30 STT distinguishes INTERIM from FINAL. Here each response crosses a real socket.
test("sends signed PCM16LE views and delivers segment finals and the EOF tail in order", options, async (t) => {
  const packets: Array<string | number[]> = [];
  const replies = [{ partial: "one" }, { text: "one two" }];
  const provider = await serve(t, (peer) => {
    peer.on("message", (data, binary) => {
      if (binary) {
        packets.push(Array.from(data as Buffer));
        peer.send(JSON.stringify(replies.shift()));
      } else {
        const text = data.toString();
        packets.push(text);
        if (text === eof) {
          peer.send(JSON.stringify({ text: "three" }));
          peer.close();
        }
      }
    });
  });
  const view = new Int16Array([123, -2, 0x1234, 456]).subarray(1, 3);
  const events = [];
  for await (const event of provider.transcribe(audio(view, new Int16Array([-32768])), new AbortController().signal)) {
    events.push(event);
  }
  assert.equal(events.length, 3);
  assert.equal(JSON.parse(packets[0] as string).config.sample_rate, 16000);
  assert.deepEqual(packets.slice(1), [[254, 255, 52, 18], [0, 128], eof]);
  assert.deepEqual(events, [
    { type: "partial", text: "one" }, { type: "final", text: "one two" }, { type: "final", text: "three" },
  ]);
});

test("empty EOF and silent hypotheses yield no transcript", options, async (t) => {
  const provider = await serve(t, (peer) => {
    peer.on("message", (data, binary) => {
      if (binary) peer.send('{"partial":""}');
      if (data.toString() === eof) peer.send('{"text":""}');
    });
  });
  for (const input of [audio(), audio(new Int16Array(320))]) {
    const stream = provider.transcribe(input, new AbortController().signal);
    assert.equal((await stream.next()).done, true);
  }
});

test("a stalled reply stops input pulls and abort closes both ends of the stream", options, async (t) => {
  let packetReceived!: () => void;
  let disconnected!: () => void;
  const received = new Promise<void>((resolve) => { packetReceived = resolve; });
  const closed = new Promise<void>((resolve) => { disconnected = resolve; });
  const provider = await serve(t, (peer) => {
    peer.once("close", disconnected);
    peer.on("message", (_data, binary) => { if (binary) packetReceived(); });
  });
  let pulls = 0;
  let inputClosed = false;
  async function* liveInput(): AsyncGenerator<PcmChunk> {
    try {
      for (;;) {
        yield { samples: new Int16Array(320), startSample: 320 * pulls++, sampleRateHz: 16000 };
      }
    } finally { inputClosed = true; }
  }
  const controller = new AbortController();
  const next = provider.transcribe(liveInput(), controller.signal).next();
  await received;
  assert.equal(pulls, 1);
  const reason = new Error("stop listening");
  controller.abort(reason);
  await assert.rejects(next, (error) => error === reason);
  await closed;
  assert.equal(inputClosed, true);
});

test("peer disconnect while input.next is pending rejects and releases the source", options, async (t) => {
  let peer!: Peer;
  let returned = 0;
  const provider = await serve(t, (socket) => { peer = socket; });
  const source: AsyncIterable<PcmChunk> = {
    [Symbol.asyncIterator]() {
      return {
        next: () => {
          peer.terminate();
          return new Promise<IteratorResult<PcmChunk>>(() => {});
        },
        async return() { returned++; return { done: true, value: undefined }; },
      };
    },
  };
  const stream = provider.transcribe(source, new AbortController().signal);
  await assert.rejects(stream.next(), (e) => e instanceof AsrError && e.code === "connection_failed");
  assert.equal(returned, 1);
});

test("early consumer exit closes the socket and releases the audio iterator", options, async (t) => {
  let release!: () => void;
  const closed = new Promise<void>((resolve) => { release = resolve; });
  const provider = await serve(t, (peer) => {
    peer.once("close", release);
    peer.on("message", (_data, binary) => { if (binary) peer.send('{"partial":"hello"}'); });
  });
  let returned = false;
  async function* live(): AsyncGenerator<PcmChunk> {
    try { yield* audio(new Int16Array([1]), new Int16Array([2])); } finally { returned = true; }
  }
  for await (const event of provider.transcribe(live(), new AbortController().signal)) {
    assert.equal(event.type, "partial");
    break;
  }
  await closed;
  assert.equal(returned, true);
});

test("abort before iteration never attempts a connection", options, async () => {
  const provider = new VoskAsrProvider("ws://127.0.0.1:1");
  const reason = new Error("cancelled");
  await assert.rejects(provider.transcribe(audio(), AbortSignal.abort(reason)).next(), (error) => error === reason);
});

for (const [name, reply] of [
  ["malformed JSON", "??"], ["wrong result shape", '{"text":42}'], ["partial EOF reply", '{"partial":"unfinished"}'],
]) {
  test(`rejects ${name} on EOF`, options, async (t) => {
    const provider = await serve(t, (peer) => {
      peer.on("message", (data) => { if (data.toString() === eof) peer.send(reply!); });
    });
    const stream = provider.transcribe(audio(), new AbortController().signal);
    await assert.rejects(stream.next(), (e) => e instanceof AsrError && e.code === "protocol_error");
  });
}

test("aborting while a caller holds a partial result promptly closes peer and source", options, async (t) => {
  let release!: () => void;
  const closed = new Promise<void>((resolve) => { release = resolve; });
  const provider = await serve(t, (peer) => {
    peer.once("close", release);
    peer.on("message", (_data, binary) => { if (binary) peer.send('{"partial":"hello"}'); });
  });
  let returned = false;
  async function* live(): AsyncGenerator<PcmChunk> {
    try { yield* audio(new Int16Array([1])); } finally { returned = true; }
  }
  const controller = new AbortController();
  const stream = provider.transcribe(live(), controller.signal);
  assert.deepEqual((await stream.next()).value, { type: "partial", text: "hello" });
  const reason = new Error("paused consumer");
  controller.abort(reason);
  await closed;
  assert.equal(returned, true);
  await assert.rejects(stream.next(), (error) => error === reason);
});

test("large inputs are split into bounded packets without losing samples", options, async (t) => {
  const packetSizes: number[] = [];
  const provider = await serve(t, (peer) => {
    peer.on("message", (data, binary) => {
      if (binary) {
        packetSizes.push((data as Buffer).length);
        peer.send('{"partial":""}');
      } else if (data.toString() === eof) peer.send('{"text":""}');
    });
  });
  const stream = provider.transcribe(audio(new Int16Array(16_001)), new AbortController().signal);
  assert.equal((await stream.next()).done, true);
  assert.ok(packetSizes.length > 1);
  assert.ok(packetSizes.every((bytes) => bytes > 0 && bytes <= 6400));
  assert.equal(packetSizes.reduce((sum, n) => sum + n, 0), 32_002);
});

const frame: PcmChunk = { sampleRateHz: 16000, startSample: 0, samples: new Int16Array([7, 12]) };
for (const [name, input] of Object.entries({
  null: [null], float: [{ ...frame, samples: new Float32Array(2) }], empty: [{ ...frame, samples: new Int16Array(0) }],
  rate: [{ ...frame, sampleRateHz: 48000 }], "nonzero first offset": [{ ...frame, startSample: 5 }],
  gap: [frame, { ...frame, startSample: 3 }], overlap: [frame, { ...frame, startSample: 1 }],
})) {
  test(`invalid_audio for ${name} PCM chunk`, options, async (t) => {
    const provider = await serve(t, (peer) => {
      peer.on("message", (data, binary) => {
        if (binary) peer.send('{"partial":""}');
        else if (data.toString() === eof) peer.send('{"text":""}');
      });
    });
    async function* chunks() { yield* input as PcmChunk[]; }
    const stream = provider.transcribe(chunks(), new AbortController().signal);
    await assert.rejects(stream.next(), (error) => error instanceof AsrError && error.code === "invalid_audio");
  });
}

test("accepts signed PCM16 from another Node VM context", options, async (t) => {
  const provider = await serve(t, (peer) => {
    peer.on("message", (data, binary) => {
      if (binary) peer.send('{"partial":""}');
      else if (data.toString() === eof) peer.send('{"text":"complete"}');
    });
  });
  const samples = runInNewContext("new Int16Array([11])") as Int16Array;
  const result = await provider.transcribe(audio(samples), new AbortController().signal).next();
  assert.deepEqual(result.value, { type: "final", text: "complete" });
});

test("cleanup failure preserves the original audio source exception", options, async (t) => {
  const provider = await serve(t, () => {});
  const sourceError = new Error("capture failed");
  const source: AsyncIterable<PcmChunk> = {
    [Symbol.asyncIterator]() {
      return {
        async next() { throw sourceError; },
        async return() { throw new Error("cleanup failed"); },
      };
    },
  };
  await assert.rejects(provider.transcribe(source, new AbortController().signal).next(), (e) => e === sourceError);
});

test("completing a final result closes the connection while the consumer is paused", options, async (t) => {
  let release!: () => void;
  const closed = new Promise<void>((resolve) => { release = resolve; });
  const provider = await serve(t, (peer) => {
    peer.once("close", release);
    peer.on("message", (data) => { if (data.toString() === eof) peer.send('{"text":"done"}'); });
  });
  const stream = provider.transcribe(audio(), new AbortController().signal);
  assert.deepEqual((await stream.next()).value, { type: "final", text: "done" });
  await closed;
  assert.equal((await stream.next()).done, true);
});

test("aborting a blocked input read reports the reason even if source cleanup also blocks", options, async (t) => {
  let notifyRead!: () => void;
  const reading = new Promise<void>((resolve) => { notifyRead = resolve; });
  let returned = false;
  const source: AsyncIterable<PcmChunk> = {
    [Symbol.asyncIterator]() {
      return {
        next() {
          notifyRead();
          return new Promise<IteratorResult<PcmChunk>>(() => {});
        },
        return() {
          returned = true;
          return new Promise<IteratorResult<PcmChunk>>(() => {});
        },
      };
    },
  };
  const provider = await serve(t, () => {});
  const controller = new AbortController();
  const result = provider.transcribe(source, controller.signal).next();
  await reading;
  const reason = new Error("upstream stalled");
  controller.abort(reason);
  await assert.rejects(result, (error) => error === reason);
  assert.equal(returned, true);
});

test("a clean peer close before the EOF result is a connection failure", options, async (t) => {
  const provider = await serve(t, (peer) => {
    peer.on("message", (data) => { if (data.toString() === eof) peer.close(1000); });
  });
  await assert.rejects(provider.transcribe(audio(), new AbortController().signal).next(),
    (error) => error instanceof AsrError && error.code === "connection_failed");
});
