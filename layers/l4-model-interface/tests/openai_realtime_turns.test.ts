import assert from "node:assert/strict";
import { once, on } from "node:events";
import test, { type TestContext } from "node:test";
import { WebSocketServer } from "ws";
import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";

const addon = process.env.MEILI_SPEECH_ADDON;
assert.ok(addon, "Set MEILI_SPEECH_ADDON to the built speech binding");
const addonPath: string = addon;
const bounded = { timeout: 6000 };

type Provider = ReturnType<typeof createOpenAiRealtimeProvider>;
async function openPeer<S>(t: TestContext, open: (provider: Provider) => Promise<S>) {
  const server = new WebSocketServer({ host: "127.0.0.1", port: 0 });
  let connections = 0;
  server.on("connection", () => ++connections);
  t.after(async () => {
    for (const client of server.clients) client.terminate();
    await new Promise<void>(resolve => server.close(() => resolve()));
  });
  await once(server, "listening");
  const addr = server.address();
  assert.ok(addr && typeof addr === "object");
  const provider = createOpenAiRealtimeProvider({
    apiKey: "local-turn-test", addonPath, endpoint: `ws://127.0.0.1:${addr.port}/v1/realtime`,
  });
  const accepted = once(server, "connection");
  const opening = open(provider);
  const [socket] = await accepted as [import("ws").WebSocket, unknown];
  const closed = once(socket, "close");
  const messages = on(socket, "message", { close: ["close"] });
  let serial = 0;
  function emit(type: string, fields: Record<string, unknown> = {}) {
    socket.send(JSON.stringify({ type, event_id: `event_${++serial}`, ...fields }));
  }
  // A pong follows all earlier frames on this socket. No wall-clock delay is
  // needed to exercise an event already buffered while the app is playing audio.
  async function delivered() {
    const pong = once(socket, "pong");
    socket.ping();
    await pong;
  }
  async function read() {
    const next = await messages.next();
    assert.equal(next.done, false, "peer connection closed early");
    return JSON.parse(next.value[0].toString());
  }
  emit("session.created", { session: { type: "realtime", id: "sess_local", model: "gpt-realtime-mini" } });
  const update = await read();
  assert.equal(update.type, "session.update");
  emit("session.updated", { session: { id: "sess_local", ...update.session } });
  return { session: await opening, closed, read, emit, delivered,
    disconnect: () => socket.terminate(), connections: () => connections };
}

async function conversation(t: TestContext) {
  const peer = await openPeer(t, provider => provider.openConversation(t.signal));
  const { session, emit, read } = peer;
  async function speak(id: string, value: number) {
    const count = 3200;
    await session.appendAudio({ startSample: 0, sampleRateHz: 16000, samples: new Int16Array(count).fill(value) });
    const committing = session.commit();
    const packets: Buffer[] = [];
    let command = await read();
    while (command.type === "input_audio_buffer.append") {
      packets.push(Buffer.from(command.audio, "base64"));
      command = await read();
    }
    const pcm = Buffer.concat(packets);
    assert.equal(pcm.length, 2 * 4800, "a new turn starts with a fresh resampler and its own tail");
    assert.ok(Math.abs(pcm.readInt16LE(2 * 2400) - value) <= 4);
    assert.equal(command.type, "input_audio_buffer.commit");
    emit("input_audio_buffer.committed", { item_id: `user_${id}` });
    assert.equal((await read()).type, "response.create");
    emit("response.created", { response: { id, status: "in_progress", output: [] } });
    const reply = await committing;
    assert.equal(reply.id, id);
    return reply;
  }
  function audio(id: string, item: string, count: number, sample: number) {
    const bytes = Buffer.alloc(2 * count);
    for (let i = 0; i < count; i++) bytes.writeInt16LE(sample, i * 2);
    emit("response.output_audio.delta", {
      response_id: id, item_id: item, output_index: 0, content_index: 0, delta: bytes.toString("base64"),
    });
  }
  function itemAdded(id: string, item: string) {
    emit("response.output_item.added", {
      response_id: id, output_index: 0, item: { id: item, type: "message", role: "assistant", status: "in_progress", content: [] },
    });
    emit("response.content_part.added", {
      response_id: id, item_id: item, output_index: 0, content_index: 0, part: { type: "audio", transcript: "" },
    });
  }
  function text(id: string, item: string, delta: string) {
    emit("response.output_audio_transcript.delta", {
      response_id: id, item_id: item, output_index: 0, content_index: 0, delta,
    });
  }
  function done(id: string, status = "completed") {
    emit("response.done", { response: { id, status, output: [] } });
  }
  return { ...peer, speak, audio, itemAdded, text, done };
}

// LiveKit exercises multiple replies on the same RealtimeSession.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L174-L182
test("two spoken turns share one WebSocket and each response starts at sample zero", bounded, async t => {
  const peer = await conversation(t);
  for (const [turn, value] of [[1, 3000], [2, -7000]]) {
    const id = `resp_${turn}`;
    const item = `assistant_${turn}`;
    const reply = await peer.speak(id, value);
    peer.itemAdded(id, item);
    peer.text(id, item, `heard ${turn}`);
    peer.audio(id, item, 3, value);
    peer.done(id);
    assert.deepEqual(await Array.fromAsync(reply.events), [
      { type: "text", text: `heard ${turn}` },
      { type: "audio", chunk: { samples: new Int16Array(3).fill(value), startSample: 0, sampleRateHz: 24000 } },
    ]);
  }
  assert.equal(peer.connections(), 1);
  await peer.session.close();
  await peer.session.close();
});

// LiveKit checks that late audio and response.done for A do not reach B. TEN's TTS
// interrupt test blocks subsequent output until the matching flush has been acknowledged.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_openai_realtime_model.py#L1472-L1508
// https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/integration_tests/tts_guarder/tests/test_append_interrupt.py#L566-L600
test("interrupt discards queued audio, truncates to played samples and isolates the next reply", bounded, async t => {
  const peer = await conversation(t);
  const reply = await peer.speak("resp_old", 5000);
  const events = reply.events[Symbol.asyncIterator]();
  peer.itemAdded(reply.id, "item_old");
  peer.audio(reply.id, "item_old", 2400, 503);
  const head = await events.next();
  assert.equal(head.done, false);
  assert.equal(head.value.type, "audio");
  assert.equal(head.value.chunk.samples.length, 2400);
  peer.audio(reply.id, "item_old", 2400, 504);
  peer.text(reply.id, "item_old", "queued before barge-in");
  await peer.delivered();
  for (const invalid of [-1, NaN, 0.5, 2401]) {
    await assert.rejects(reply.interrupt(invalid), RangeError);
  }
  let completed = false;
  const interrupted = reply.interrupt(1207).then(result => { completed = true; return result; });
  const commands = new Set<string>();

  for (let n = 0; n < 2; n++) {
    const command = await peer.read();
    assert.ok(!commands.has(command.type), "duplicate interruption command");
    commands.add(command.type);
    if (command.type === "response.cancel") {
      assert.equal(command.response_id, "resp_old");
      peer.done("resp_unrelated", "cancelled");
      await peer.delivered();
      assert.equal(completed, false, "wait for the matching cancellation");
      peer.done("resp_old", "cancelled");
    } else {
      assert.equal(command.type, "conversation.item.truncate");
      assert.equal(command.item_id, "item_old");
      assert.equal(command.content_index, 0);
      assert.equal(command.audio_end_ms, 50, "use the 24 kHz playback cursor, not received samples");
      const coordinates = { content_index: 0, audio_end_ms: 50 };
      peer.emit("conversation.item.truncated", { ...coordinates, item_id: "item_unrelated" });
      await peer.delivered();
      assert.equal(completed, false, "wait for the matching truncation");
      peer.emit("conversation.item.truncated", { ...coordinates, item_id: "item_old" });
    }
  }
  assert.deepEqual(await interrupted, { status: "cancelled", audioEndMs: 50 });
  assert.equal((await events.next()).done, true, "muted queued audio and text must not escape");
  const next = await peer.speak("resp_new", -3000);
  peer.itemAdded(next.id, "item_new");
  peer.audio("resp_old", "item_old", 29, 2222);
  peer.text("resp_old", "item_old", "late old transcript");
  peer.done("resp_old", "cancelled");
  peer.audio(next.id, "item_new", 3, -845);
  peer.text(next.id, "item_new", "new reply");
  peer.done(next.id);
  assert.deepEqual(await Array.fromAsync(next.events), [
    { type: "audio", chunk: { samples: Int16Array.of(-845, -845, -845), sampleRateHz: 24000, startSample: 0 } },
    { type: "text", text: "new reply" },
  ]);
  assert.equal(peer.connections(), 1);
  await peer.session.close();
});

// LiveKit deletes unplayed audio and truncates partly played audio. VideoSDK
// Agents 1.0.30 inference/realtime.py:521-542 also interrupts its output track.
// Here generation has already finished: only the server-side history edit is needed.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_openai_realtime_model.py#L1537-L1550
// https://pypi.org/project/videosdk-agents/1.0.30/#files
for (const played of [0, 361]) {
  test(`interrupt after response.done edits history for ${played} played samples without cancelling generation`, bounded, async t => {
    const peer = await conversation(t);
    const reply = await peer.speak("resp_completed", 2400);
    const item = "item_completed";
    peer.itemAdded(reply.id, item);
    peer.audio(reply.id, item, 1440, 999);
    peer.done(reply.id);
    const output = await Array.fromAsync(reply.events);
    assert.equal(output.length, 1);
    assert.equal(output[0].type, "audio");
    const result = reply.interrupt(played);
    const command = await peer.read();
    assert.equal(command.item_id, item);
    const milliseconds = Math.floor(played / 24);
    if (played) {
      assert.equal(command.type, "conversation.item.truncate");
      assert.equal(command.content_index, 0);
      assert.equal(command.audio_end_ms, milliseconds);
      peer.emit("conversation.item.truncated", { item_id: item, content_index: 0, audio_end_ms: milliseconds });
    } else {
      assert.equal(command.type, "conversation.item.delete");
      peer.emit("conversation.item.deleted", { item_id: item });
    }
    assert.deepEqual(await result, { status: "completed", audioEndMs: milliseconds });
    // Any spurious response.cancel would be the next wire event and fail this turn.
    const followup = await peer.speak("resp_followup", 3500);
    peer.itemAdded(followup.id, "item_followup");
    peer.text(followup.id, "item_followup", "still listening");
    peer.done(followup.id);
    assert.deepEqual(await Array.fromAsync(followup.events), [{ type: "text", text: "still listening" }]);
    await peer.session.close();
  });
}

test("a disconnect before the interruption is acknowledged rejects the pending operation", bounded, async t => {
  const peer = await conversation(t);
  const reply = await peer.speak("resp_interrupted", 2000);
  peer.itemAdded(reply.id, "item_interrupted");
  peer.audio(reply.id, "item_interrupted", 1200, 50);
  const head = await reply.events[Symbol.asyncIterator]().next();
  assert.equal(head.done, false);
  const interrupted = assert.rejects(reply.interrupt(240), { code: "connection_failed" });
  const command = await peer.read();
  assert.ok(["response.cancel", "conversation.item.truncate"].includes(command.type));
  peer.disconnect();
  await interrupted;
});

// In LiveKit's OpenAI plugin a cancel can lose the race to response.done. Verify
// that only the error correlated with our own cancel is benign in the next turn.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_openai_realtime_model.py#L389-L398
test("a late cancel-not-active error belongs to its cancel request, not the next response", bounded, async t => {
  const peer = await conversation(t);
  const first = await peer.speak("resp_race", 1000);
  peer.itemAdded(first.id, "item_race");
  peer.audio(first.id, "item_race", 2400, 310);
  const chunk = await first.events[Symbol.asyncIterator]().next();
  assert.equal(chunk.value.type, "audio");
  const result = first.interrupt(240);
  let cancelId: string | undefined;
  for (let i = 0; i < 2; ++i) {
    const cmd = await peer.read();
    if (cmd.type === "response.cancel") {
      assert.equal(cmd.response_id, first.id);
      assert.equal(typeof cmd.event_id, "string");
      assert.ok(cmd.event_id.length > 0);
      cancelId = cmd.event_id;
      peer.done(first.id, "completed");
    } else {
      assert.equal(cmd.type, "conversation.item.truncate");
      peer.emit("conversation.item.truncated", { item_id: "item_race", content_index: 0, audio_end_ms: 10 });
    }
  }
  assert.deepEqual(await result, { status: "completed", audioEndMs: 10 });
  assert.ok(cancelId);
  const second = await peer.speak("resp_after_race", 2000);
  peer.itemAdded(second.id, "item_next");
  function cancelError(eventId: string) {
    peer.emit("error", { error: {
      event_id: eventId, type: "invalid_request_error", code: "response_cancel_not_active",
      message: "Cancellation failed: no active response found",
    } });
  }
  cancelError(cancelId);
  const events = second.events[Symbol.asyncIterator]();
  peer.text(second.id, "item_next", "next response is alive");
  assert.deepEqual((await events.next()).value, { type: "text", text: "next response is alive" });
  const unmatched = assert.rejects(events.next(), { code: "provider_error" });
  cancelError("cancel_unrelated_request_id");
  await unmatched;
});

// The single-turn API uses the same transport. Direct stream callers must still
// be able to cancel through either endpoint without a second external signal.
test("single-turn input.abort wakes a pending output read with the original reason", bounded, async t => {
  const peer = await openPeer(t, provider => provider.open(t.signal));
  const reader = peer.session.output.getReader();
  const reason = new Error("capture stopped");
  const rejected = assert.rejects(reader.read(), error => error === reason);
  await peer.session.input.abort(reason);
  await rejected;
  await peer.closed;
});

test("single-turn output.cancel before its first pull stops the input with the original reason", bounded, async t => {
  const peer = await openPeer(t, provider => provider.open(t.signal));
  const writer = peer.session.input.getWriter();
  const reason = new Error("speaker stopped");
  const rejected = assert.rejects(writer.closed, error => error === reason);
  await peer.session.output.cancel(reason);
  await rejected;
  await peer.closed;
});

test("a completion without a response ID rejects the active reply with a protocol error", bounded, async t => {
  const peer = await conversation(t);
  const reply = await peer.speak("resp_active", 1200);
  peer.itemAdded(reply.id, "item_active");
  const events = reply.events[Symbol.asyncIterator]();
  peer.text(reply.id, "item_active", "prefix");
  assert.deepEqual((await events.next()).value, { type: "text", text: "prefix" });
  const rejected = assert.rejects(events.next(), { code: "protocol_error" });
  peer.emit("response.done", { response: { status: "completed", output: [] } });
  await rejected;
  await peer.closed;
});

test("a rejected write through the single-turn port also fails the pending reader and closes the socket", bounded, async t => {
  const peer = await openPeer(t, provider => provider.open(t.signal));
  const writer = peer.session.input.getWriter();
  const reader = peer.session.output.getReader();
  const pending = reader.read().catch((reason: unknown) => reason);
  const failure: unknown = await writer.write({
    startSample: 7, sampleRateHz: 16000, samples: Int16Array.of(1),
  }).catch((reason: unknown) => reason);
  assert.ok(failure instanceof TypeError);
  assert.equal(await pending, failure);
  await peer.closed;
});
