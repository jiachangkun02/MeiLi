import assert from "node:assert/strict";
import { on, once } from "node:events";
import { createServer, type IncomingMessage } from "node:http";
import test, { type TestContext } from "node:test";
import { inspect } from "node:util";
import { WebSocketServer, type WebSocket } from "ws";
import { streamRealtime, type PcmChunk } from "@meili/model-interface";
import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";

const path = process.env.MEILI_SPEECH_ADDON;
assert.ok(path, "Set MEILI_SPEECH_ADDON to the native speech binding");
const addonPath: string = path;
const apiKey = "local-protocol-test-credential";
const instructions = "Reply with a short greeting.";
const options = { timeout: 5000 };

async function localServer(t: TestContext) {
  const server = new WebSocketServer({ host: "127.0.0.1", port: 0 });
  t.after(async () => {
    for (const socket of server.clients) socket.terminate();
    await new Promise<void>(resolve => server.close(() => resolve()));
  });
  await once(server, "listening");
  const address = server.address();
  assert.ok(address && typeof address === "object");
  const endpoint = `ws://127.0.0.1:${address.port}/v1/realtime`;
  return { server, provider: createOpenAiRealtimeProvider({ apiKey, instructions, endpoint, addonPath }) };
}

async function accept(server: WebSocketServer) {
  const [socket, request] = await once(server, "connection") as [WebSocket, IncomingMessage];
  const messages = on(socket, "message", { close: ["close"] });
  const closed = once(socket, "close");
  let id = 0;
  function send(type: string, fields: Record<string, unknown> = {}) {
    socket.send(JSON.stringify({ type, event_id: `event_${++id}`, ...fields }));
  }
  async function read() {
    const packet = await messages.next();
    assert.equal(packet.done, false, "client closed before its next protocol event");
    assert.equal(packet.value[1], false, "GA client events must be JSON text");
    return JSON.parse(packet.value[0].toString());
  }
  send("session.created", { session: { type: "realtime", id: "sess_local", model: "gpt-realtime-mini" } });
  const update = await read();
  assert.equal(update.type, "session.update");
  return { socket, request, read, send, closed, session: update.session,
    acknowledge() { send("session.updated", { session: { id: "sess_local", ...update.session } }); } };
}

type Peer = Awaited<ReturnType<typeof accept>>;

async function readTurn(peer: Peer, onFirstAppend?: () => void) {
  const packets: Buffer[] = [];
  let event = await peer.read();
  while (event.type === "input_audio_buffer.append") {
    assert.equal(typeof event.audio, "string");
    packets.push(Buffer.from(event.audio, "base64"));
    if (packets.length === 1) onFirstAppend?.();
    event = await peer.read();
  }
  assert.equal(event.type, "input_audio_buffer.commit");
  peer.send("input_audio_buffer.committed", { item_id: "item_user", previous_item_id: null });
  assert.equal((await peer.read()).type, "response.create");
  peer.send("response.created", { response: { id: "resp_local", status: "in_progress", output: [] } });
  return Buffer.concat(packets);
}

const part = { response_id: "resp_local", item_id: "item_reply", output_index: 0, content_index: 0 };

function toneFrame(startSample: number, length: number): PcmChunk {
  const samples = Int16Array.from({ length }, (_, i) =>
    Math.round(16_000 * Math.sin(2 * Math.PI * 440 * (startSample + i) / 16_000)));
  return { startSample, samples, sampleRateHz: 16_000 };
}

// LiveKit tests push 440 Hz and check the rate, channels and samples of the audio reply.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L188-L216
test("sends 24 kHz PCM after configuration, commits the turn and consumes ordered audio and transcript deltas", options, async t => {
  const { server, provider } = await localServer(t);
  const accepting = accept(server);
  let opened = false;
  const firstAppend = Promise.withResolvers<void>();
  t.after(() => firstAppend.resolve());
  const stream = streamRealtime(provider, async function* () {
    opened = true;
    yield toneFrame(0, 4_123);
    await firstAppend.promise;
    yield toneFrame(4_123, 3_877);
  }, t.signal);
  const first = stream.next();
  const peer = await accepting;
  const url = new URL(peer.request.url!, "http://localhost");
  assert.equal(url.pathname, "/v1/realtime");
  assert.equal(url.searchParams.get("model"), "gpt-realtime-mini");
  assert.ok(!url.href.includes(apiKey));
  assert.equal(peer.request.headers.authorization, `Bearer ${apiKey}`);
  assert.equal(peer.session.type, "realtime");
  assert.equal(peer.session.instructions, instructions);
  assert.deepEqual(peer.session.output_modalities, ["audio"]);
  assert.deepEqual(peer.session.audio.input.format, { type: "audio/pcm", rate: 24_000 });
  assert.deepEqual(peer.session.audio.output.format, { type: "audio/pcm", rate: 24_000 });
  assert.equal(peer.session.audio.input.turn_detection, null);
  assert.equal(opened, false, "capture must wait for session.updated");
  peer.acknowledge();
  const pcm = await readTurn(peer, firstAppend.resolve);
  assert.equal(pcm.length, 12_000 * 2);
  const crossings = [];
  let energy = 0;
  let previous = 0;
  for (let i = 0; i < pcm.length / 2; i++) {
    const sample = pcm.readInt16LE(i * 2);
    if (i && previous <= 0 && sample > 0) crossings.push(i);
    energy += sample ** 2;
    previous = sample;
  }
  assert.ok(Math.abs(Math.sqrt(energy / 12_000) - 16000 / Math.SQRT2) < 100);
  assert.ok(Math.abs((crossings.length - 1) * 24000 / (crossings.at(-1)! - crossings[0]) - 440) < 2);
  peer.send("response.output_audio_transcript.delta", { ...part, delta: "Hello" });
  assert.deepEqual(await first, { done: false, value: { type: "text", text: "Hello" } });
  for (const bytes of [[0xff, 0xff, 0x34, 0x12], [0, 0x80]]) {
    peer.send("response.output_audio.delta", { ...part, delta: Buffer.from(bytes).toString("base64") });
  }
  peer.send("response.output_audio_transcript.done", { ...part, transcript: "Hello" });
  peer.send("response.done", { response: { id: "resp_local", status: "completed", output: [] } });
  assert.deepEqual(await Array.fromAsync(stream), [
    { type: "audio", chunk: { sampleRateHz: 24_000, startSample: 0, samples: Int16Array.of(-1, 0x1234) } },
    { type: "audio", chunk: { sampleRateHz: 24_000, startSample: 2, samples: Int16Array.of(-32768) } },
  ]);
  await peer.closed;
});

function utterance() {
  return (async function* () { yield toneFrame(0, 3200); })();
}

for (const [name, input, output] of [
  ["different input sample rate", { format: { type: "audio/pcm", rate: 16000 } }, {}],
  ["compressed output", {}, { format: { type: "audio/pcmu" } }],
  ["different output sample rate", {}, { format: { type: "audio/pcm", rate: 48000 } }],
  ["server-owned turns", { turn_detection: { type: "server_vad" } }, {}],
] as const) {
  test(`a session configured for ${name} is rejected before capture starts`, options, async t => {
    const { server, provider } = await localServer(t);
    const accepting = accept(server);
    let captures = 0;
    const stream = streamRealtime(provider, () => {
      ++captures;
      throw new Error("unexpected capture during configuration");
    }, t.signal);
    const rejected = assert.rejects(stream.next(), error =>
      error instanceof Error && "code" in error && error.code === "protocol_error");
    const peer = await accepting;
    const config = peer.session;
    peer.send("session.updated", { session: { ...config, audio: {
      input: { ...config.audio.input, ...input }, output: { ...config.audio.output, ...output },
    } } });
    await rejected;
    assert.equal(captures, 0);
    await peer.closed;
  });
}

// LiveKit reports fatal service errors and unsuccessful response.done separately.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_openai_realtime_model.py#L365-L378
const terminalCases: Array<[string, string, (peer: Peer) => void]> = [
  ["server error", "provider_error", peer => peer.send("error", { error: {
    type: "invalid_request_error", code: "insufficient_quota", message: `rejected request with ${apiKey}`,
  } })],
  ["failed response", "provider_error", peer => peer.send("response.done", { response: {
    id: "resp_local", status: "failed", output: [],
    status_details: { type: "failed", error: { type: "server_error", message: `provider echoed ${apiKey}` } },
  } })],
  ["incomplete response", "provider_error", peer => peer.send("response.done", { response: {
    id: "resp_local", status: "incomplete", output: [],
    status_details: { type: "incomplete", reason: "max_output_tokens" },
  } })],
  ["truncated PCM16 sample", "protocol_error", peer => peer.send("response.output_audio.delta", { ...part, delta: "AQ==" })],
  ["normal WebSocket close before response.done", "connection_failed", peer => peer.socket.close(1000)],
  ["broken WebSocket", "connection_failed", peer => peer.socket.terminate()],
];

for (const [name, code, interrupt] of terminalCases) {
  test(`${name} rejects after an already delivered prefix`, options, async t => {
    const { server, provider } = await localServer(t);
    const accepting = accept(server);
    const stream = streamRealtime(provider, utterance, t.signal);
    const first = stream.next();
    const peer = await accepting;
    peer.acknowledge();
    await readTurn(peer);
    peer.send("response.output_audio_transcript.delta", { ...part, delta: "prefix" });
    assert.deepEqual((await first).value, { type: "text", text: "prefix" });
    const rejected = assert.rejects(stream.next(), error => {
      assert.ok(error instanceof Error && "code" in error);
      assert.equal(error.code, code);
      if (name === "server error") assert.match(error.message, /insufficient_quota/);
      assert.ok(!inspect(error, { depth: 8 }).includes(apiKey), "error exposed the request credential");
      return true;
    });
    interrupt(peer);
    await rejected;
    await peer.closed;
  });
}

// TEN cancels a waiting handshake. VideoSDK's vsaiortc MediaRelay tests stop one
// consumer and read from another; here two sessions share one provider instead.
// https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/fish_audio_tts_python/tests/test_client_cancel.py#L137-L160
// https://pypi.org/project/vsaiortc/0.0.18/#files (tests/test_contrib_media.py::test_audio_stop_consumer)
test("cancelling an unacknowledged session releases the socket while another session finishes", options, async t => {
  const { server, provider } = await localServer(t);
  const firstConnection = accept(server);
  let captureOpens = 0;
  const controller = new AbortController();
  const first = streamRealtime(provider, () => { ++captureOpens; return utterance(); }, controller.signal);
  const reason = new Error("cancel waiting session");
  const rejected = assert.rejects(first.next(), error => error === reason);
  const blockedPeer = await firstConnection;

  const secondConnection = accept(server);
  const second = streamRealtime(provider, utterance, t.signal);
  const reply = Array.fromAsync(second);
  const peer = await secondConnection;
  peer.acknowledge();
  await readTurn(peer);
  controller.abort(reason);
  await rejected;
  await blockedPeer.closed;
  assert.equal(captureOpens, 0);
  peer.send("response.output_audio.delta", { ...part, delta: "BQA=" });
  peer.send("response.done", { response: { id: "resp_local", status: "completed", output: [] } });
  assert.deepEqual(await reply, [{ type: "audio", chunk: {
    sampleRateHz: 24000, startSample: 0, samples: Int16Array.of(5),
  } }]);
});

test("rejects endpoints that could forward the bearer credential outside the service or loopback", () => {
  for (const endpoint of [
    "ws://api.openai.com/v1/realtime", "wss://api.openai.com.invalid/v1/realtime",
    "ws://127.0.0.1.invalid/v1/realtime", "wss://api.openai.com@unrelated.invalid/v1/realtime",
  ]) {
    assert.throws(() => createOpenAiRealtimeProvider({ endpoint, apiKey, addonPath }), TypeError);
  }
});

test("a rejected WebSocket upgrade reports the HTTP status without opening capture or exposing the response body", options, async t => {
  const server = createServer();
  server.on("upgrade", (_req, socket) => {
    socket.end(`HTTP/1.1 401 Unauthorized\r\nConnection: close\r\nContent-Length: ${apiKey.length}\r\n\r\n${apiKey}`);
  });
  server.listen(0, "127.0.0.1");
  t.after(() => new Promise<void>(resolve => server.close(() => resolve())));
  await once(server, "listening");
  const address = server.address();
  assert.ok(address && typeof address === "object");
  const provider = createOpenAiRealtimeProvider({ apiKey, addonPath, endpoint: `ws://127.0.0.1:${address.port}/v1/realtime` });
  let captures = 0;
  const stream = streamRealtime(provider, () => { ++captures; return utterance(); }, t.signal);
  await assert.rejects(stream.next(), error => {
    assert.ok(error instanceof Error && "code" in error);
    assert.equal(error.code, "connection_failed");
    assert.match(error.message, /\b401\b/);
    assert.ok(!inspect(error, { depth: 8 }).includes(apiKey));
    return true;
  });
  assert.equal(captures, 0);
});
