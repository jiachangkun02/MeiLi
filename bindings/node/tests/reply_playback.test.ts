import assert from "node:assert/strict";
import test from "node:test";
import { openAlsaReplyPlayback } from "../reply_playback.ts";

const addon = process.env.MEILI_SPEECH_ADDON!;
test("a drained reply counts the short 24 kHz tail once through a real ALSA null PCM", async () => {
  const output = openAlsaReplyPlayback(addon, "null");
  const count = 14_543;
  await output.write({ samples: new Int16Array(count).fill(1250), startSample: 0, sampleRateHz: 24000 });
  await output.drain();
  assert.equal(output.stop(), count);
  await output.drain();
  assert.equal(output.stop(), count);
});

test("stopping before the first write or before an ALSA frame was produced returns zero", async () => {
  const unopened = openAlsaReplyPlayback("not-loaded");
  assert.equal(unopened.stop(), 0);
  const tiny = openAlsaReplyPlayback(addon, "null");
  await tiny.write({ samples: Int16Array.of(15), startSample: 0, sampleRateHz: 24000 });
  assert.equal(tiny.stop(), 0);
  await tiny.drain();
});
