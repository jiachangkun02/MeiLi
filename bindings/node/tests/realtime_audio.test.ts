import assert from "node:assert/strict";
import test from "node:test";
import { createRealtimeInputFramer } from "../speech_audio.ts";

test("Realtime input preserves a fragmented 440 Hz tone and flushes the 24 kHz short tail once", () => {
  const framer = createRealtimeInputFramer(process.env.MEILI_SPEECH_ADDON!);
  const amplitude = 12_000;
  const input = Int16Array.from({ length: 32_042 }, (_, i) =>
    Math.round(amplitude * Math.sin(2 * Math.PI * 440 * i / 16_000)));
  const frames: Int16Array[] = [];
  for (const block of [input.subarray(0, 17), input.subarray(17, 192), input.subarray(192)]) {
    frames.push(...framer.push(block));
    block.fill(0);
  }
  assert.ok(frames.length > 0);
  assert.ok(frames.every(frame => frame.length === 480));
  frames.push(...framer.flush());
  assert.deepEqual(frames.map(frame => frame.length), [...Array(100).fill(480), 63]);
  assert.deepEqual(framer.flush(), []);
  assert.throws(() => Array.from(framer.push(new Int16Array(1))), { code: "invalid_state" });
  // Comparing against a 24 kHz reference checks frequency, phase, and amplitude across input boundaries.
  for (const [n, frame] of frames.entries()) {
    for (let i = 0; i < frame.length; i++) {
      const offset = n * 480 + i;
      if (offset < 200 || offset >= 48_063 - 200) continue;
      const expected = amplitude * Math.sin(2 * Math.PI * 440 * offset / 24_000);
      assert.ok(Math.abs(frame[i] - expected) < 16, `sample ${offset}: ${frame[i]} vs ${expected}`);
    }
  }
});
