import assert from "node:assert/strict";
import test from "node:test";
import type { PcmChunk, RealtimeConversation, RealtimeReply } from "@meili/model-interface";
import { fixture, normalizedSpokenDigits, runDeviceScenario } from "./voice_device_scenario.ts";

test("the reply repeats exactly the interrupting digits, optionally acknowledging them", () => {
  for (const text of ["742", "Seven, four, two.", "Got it. 7, 4, 2.",
    "Got it. I'll repeat those digits one by one: seven... four... two..."]) {
    assert.equal(normalizedSpokenDigits(text), "742");
  }
  for (const text of ["Not 742", "Okay, 724", "742 or 427", "Seven forty-two.", "I didn't hear 742.",
    "Three digits: 427 or 742", "Nine. Seven four two.", "Did you say 742?"]) {
    assert.notEqual(normalizedSpokenDigits(text), "742");
  }
});

// The null sink and ALSA capture may shift phase by a few samples. Match a voiced
// landmark in each third independently, checking that capture retained the words in order.
function assertUtterance(expected: Int16Array, captured: Int16Array) {
  const window = 800;
  let last = -1;
  for (let part = 0; part < 3; part++) {
    let landmark = 0, power = 0;
    const end = Math.floor(expected.length * (part + 1) / 3);
    for (let i = Math.floor(expected.length * part / 3); i + window < end; i += 80) {
      let energy = 0;
      for (let j = 0; j < window; j += 8) energy += expected[i + j] ** 2;
      if (energy > power) { power = energy; landmark = i; }
    }
    assert.ok(power > 0);
    let best = -1, location = -1;
    for (let i = last + 1; i + window <= captured.length; i++) {
      let dot = 0, energy = 0;
      for (let j = 0; j < window; j += 8) {
        const value = captured[i + j];
        dot += value * expected[landmark + j];
        energy += value * value;
      }
      const score = dot / Math.sqrt(energy * power);
      if (score > best) { best = score; location = i; }
    }
    assert.ok(best > 0.85, `missing voiced landmark ${part + 1}; normalized correlation ${best}`);
    last = location;
  }
}

function audio(startSample: number, count: number, pitch: number) {
  return {
    type: "audio" as const,
    chunk: { samples: Int16Array.from({ length: count }, (_, i) => Math.round(8000 * Math.sin(2 * Math.PI * pitch * (startSample + i) / 24000))),
      sampleRateHz: 24000, startSample },
  };
}

test("real microphone VAD interrupts real playback and submits the interrupting utterance intact",
  { timeout: 45_000 }, async t => {
    const references = await Promise.all(["count-to-fifty", "seven-four-two"].map(async name => {
      const bytes = await fixture(name);
      return Int16Array.from({ length: bytes.length / 2 }, (_, i) => bytes.readInt16LE(i * 2));
    }));
    let turn = 0, samples = 0;
    let frames: PcmChunk[] = [];
    let stopped = false;
    const session: RealtimeConversation = {
      async appendAudio(chunk) {
        assert.equal(chunk.startSample, samples);
        frames.push(chunk);
        samples += chunk.samples.length;
      },
      async commit(): Promise<RealtimeReply> {
        assert.ok(turn < references.length);
        const captured = new Int16Array(samples);
        for (const frame of frames) captured.set(frame.samples, frame.startSample);
        assertUtterance(references[turn], captured);
        frames = [];
        samples = 0;
        if (++turn === 1) {
          return { id: "counting", events: (async function* () {
            for (let start = 0; !stopped; start += 2400) yield audio(start, 2400, 440);
          })(), async interrupt(played) {
            stopped = true;
            return { status: "cancelled", audioEndMs: Math.floor(played / 24) };
          } };
        }
        assert.ok(stopped, "second submission preceded interruption acknowledgement");
        return { id: "digits", events: (async function* () {
          yield { type: "text", text: "Seven, four, two." };
          yield audio(0, 7200, 660);
        })(), async interrupt() { throw new Error("unexpected interruption"); } };
      },
      async close() {},
    };
    const result = await runDeviceScenario(async () => session, AbortSignal.any([t.signal, AbortSignal.timeout(40_000)]));
    t.diagnostic(`virtual device played ${result.playedSamples}/${result.submitted} samples before VAD stopped playback; history retained ${result.audioEndMs} ms, second reply played ${result.secondSamples} samples`);
  });
