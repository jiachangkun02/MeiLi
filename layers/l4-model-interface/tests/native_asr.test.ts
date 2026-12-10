import assert from "node:assert/strict";
import { once } from "node:events";
import test from "node:test";
import { WebSocketServer } from "ws";
import { frameSpeechAudio } from "../../../bindings/node/speech_audio.ts";
import type { AsrProvider, PcmChunk } from "../src/asr.ts";
import { VoskAsrProvider } from "../src/vosk.ts";

const addon = process.env.MEILI_SPEECH_ADDON;
assert.ok(addon, "Set MEILI_SPEECH_ADDON to the built meili_speech.node");
const addonPath: string = addon;

test("a provider receives continuous 16 kHz PCM including the real short tail", async () => {
  const input = new Int16Array(48_123).fill(6500);
  async function* source() {
    yield input.subarray(0, 137);
    yield input.subarray(137);
  }
  const seen: PcmChunk[] = [];
  const provider: AsrProvider = {
    async *transcribe(audio) {
      for await (const chunk of audio) seen.push(chunk);
      yield { type: "final", text: "end" };
    },
  };
  const signal = new AbortController().signal;
  const events = await Array.fromAsync(provider.transcribe(frameSpeechAudio(addonPath, source(), signal), signal));
  assert.deepEqual(events, [{ type: "final", text: "end" }]);
  assert.equal(seen.length, 51);
  for (const [i, chunk] of seen.entries()) {
    assert.equal(chunk.sampleRateHz, 16000);
    assert.equal(chunk.startSample, i * 320);
    assert.equal(chunk.samples.length, i < 50 ? 320 : 41);
  }
  assert.ok(seen[25].samples.every(sample => Math.abs(sample - 6500) <= 2));
});

// TEN finalizes two turns on one ASR extension. Exercise the same boundary through MeiLi's native framer and Vosk adapter.
// https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/ai_agents/agents/ten_packages/extension/azure_asr_python/tests/test_same_session_finalize_disconnect.py#L69-L87
test("two turns on one ASR provider each send their own PCM tail and receive their own final", { timeout: 5000 }, async (t) => {
  const server = new WebSocketServer({ host: "127.0.0.1", port: 0 });
  t.after(async () => {
    for (const socket of server.clients) socket.terminate();
    await new Promise<void>(resolve => server.close(() => resolve()));
  });
  const turns: Buffer[][] = [];
  server.on("connection", peer => {
    const packets: Buffer[] = [];
    turns.push(packets);
    peer.on("message", (data, binary) => {
      if (binary) {
        packets.push(data as Buffer);
        peer.send('{"partial":""}');
      } else if (JSON.parse(data.toString()).eof === 1) {
        // Attach the final to the audio observed on this connection.
        const pcm = Buffer.concat(packets);
        const middle = Math.floor(pcm.length / 4) * 2;
        const positive = pcm.length >= 2 && pcm.readInt16LE(middle) > 0;
        const text = positive ? "positive" : "negative";
        peer.send(JSON.stringify({ text }));
      }
    });
  });
  await once(server, "listening");
  const address = server.address();
  assert.ok(address && typeof address === "object");
  const provider = new VoskAsrProvider(`ws://127.0.0.1:${address.port}`);

  for (const [length, level, text] of [[9723, 6500, "positive"], [5781, -6500, "negative"]] as const) {
    async function* input() { yield new Int16Array(length).fill(level); }
    const framed = frameSpeechAudio(addonPath, input(), t.signal);
    const events = await Array.fromAsync(provider.transcribe(framed, t.signal));
    assert.deepEqual(events, [{ type: "final", text }]);
  }
  // At 16 kHz the two turns contain 3241 and 1927 samples, respectively.
  assert.deepEqual(turns.map(packets => packets.map(packet => packet.length / 2)), [
    [...Array(10).fill(320), 41],
    [...Array(6).fill(320), 7],
  ]);
});

test("cancelling after a live frame releases the source without pulling more input", async () => {
  const controller = new AbortController();
  const reason = new Error("caption stream closed");
  let closed = false;
  async function* live() {
    try {
      for (;;) {
        assert.equal(controller.signal.aborted, false, "pulled a cancelled source");
        yield new Int16Array(960);
      }
    } finally { closed = true; }
  }
  const output = frameSpeechAudio(addonPath, live(), controller.signal);
  assert.equal((await output.next()).value?.startSample, 0);
  controller.abort(reason);
  await assert.rejects(output.next(), error => error === reason);
  assert.equal(closed, true);
});

test("a detached PCM view is rejected even when its length reads as zero", async () => {
  const input = new Int16Array(960);
  input.buffer.transfer();
  async function* source() { yield input; }
  const stream = frameSpeechAudio(addonPath, source(), new AbortController().signal);
  await assert.rejects(stream.next(), { name: "TypeError" });
});
