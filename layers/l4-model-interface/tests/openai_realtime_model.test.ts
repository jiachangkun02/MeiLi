import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";
import { streamRealtime, type PcmChunk } from "@meili/model-interface";
import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";

// Explicit opt-in: this test sends the bundled synthetic utterance to OpenAI.
test("gpt-realtime-mini hears three spoken digits and replies with non-silent audio", { timeout: 45_000 }, async t => {
  const apiKey = process.env.OPENAI_API_KEY;
  const addonPath = process.env.MEILI_SPEECH_ADDON;
  assert.ok(apiKey, "Set OPENAI_API_KEY for the live Realtime test");
  assert.ok(addonPath, "Set MEILI_SPEECH_ADDON to the built meili_speech.node");
  const recording = await readFile(new URL("./fixtures/seven-four-two.s16le", import.meta.url));
  assert.ok(recording.length > 3200 && recording.length % 2 === 0);
  const samples = Int16Array.from({ length: recording.length / 2 }, (_, i) => recording.readInt16LE(2 * i));
  async function* audio(signal: AbortSignal): AsyncGenerator<PcmChunk> {
    for (let startSample = 0; startSample < samples.length; startSample += 320) {
      signal.throwIfAborted();
      yield { sampleRateHz: 16000, startSample, samples: samples.subarray(startSample, startSample + 320) };
    }
  }
  const provider = createOpenAiRealtimeProvider({
    apiKey, addonPath, model: "gpt-realtime-mini",
    instructions: "Repeat the digits you hear, one by one, in English. Say only the digits in the same order.",
  });
  const signal = AbortSignal.any([t.signal, AbortSignal.timeout(40_000)]);
  let transcript = "";
  let outputSamples = 0;
  let sumSquares = 0;
  for await (const event of streamRealtime(provider, audio, signal)) {
    if (event.type === "text") {
      transcript += event.text;
    } else {
      const chunk = event.chunk;
      assert.equal(chunk.sampleRateHz, 24_000);
      assert.equal(chunk.startSample, outputSamples);
      assert.ok(chunk.samples.length > 0);
      for (const sample of chunk.samples) sumSquares += sample * sample;
      outputSamples += chunk.samples.length;
    }
  }
  const digits = transcript.trim().toLowerCase()
    .replace(/seven/g, "7").replace(/four/g, "4").replace(/two/g, "2").replace(/[\s.,!?-]+/g, "");
  assert.equal(digits, "742", "The spoken reply should repeat the input digits");
  assert.ok(outputSamples >= 2400 && Math.sqrt(sumSquares / outputSamples) > 20, "Expected audible PCM");
  t.diagnostic(`gpt-realtime-mini returned digits ${digits}, ${outputSamples} mono PCM16 samples at 24000 Hz; input ${samples.length} samples at 16000 Hz`);
});
