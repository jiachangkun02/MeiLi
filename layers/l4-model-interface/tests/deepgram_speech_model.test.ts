import assert from "node:assert/strict";
import test from "node:test";
import { synthesizeSpeech, type TtsProvider } from "@meili/model-interface";
import { framePlaybackAudio, frameSpeechAudio } from "../../../bindings/node/speech_audio.ts";

const speak = "https://api.deepgram.com/v1/speak?model=aura-2-thalia-en&encoding=linear16&sample_rate=24000&container=none";
const listen = "https://api.deepgram.com/v1/listen?model=nova-3&language=en&encoding=linear16&sample_rate=16000&channels=1";
const phrase = "The sky is blue today.";

async function post(url: typeof speak | typeof listen, key: string, body: string | Uint8Array<ArrayBuffer>, signal: AbortSignal) {
  const operation = url === speak ? "speak" : "listen";
  const response = await fetch(url, {
    method: "POST",
    redirect: "error",
    signal,
    headers: {
      Authorization: `Token ${key}`,
      "Content-Type": url === speak ? "application/json" : "application/octet-stream",
    },
    body,
  }).catch(() => { throw new Error(`Deepgram ${operation} request failed`); });
  if (!response.ok) {
    await response.body?.cancel().catch(() => {});
    throw new Error(`Deepgram ${operation} HTTP ${response.status}`);
  }
  return response;
}

test("Deepgram speech survives 24 kHz synthesis, 48 kHz playback and 16 kHz recognition", { timeout: 60_000 }, async t => {
  const key = process.env.DEEPGRAM_API_KEY;
  const addon = process.env.MEILI_SPEECH_ADDON;
  assert.ok(key, "Set DEEPGRAM_API_KEY for the Deepgram speech test");
  assert.ok(addon, "Set MEILI_SPEECH_ADDON to the built meili_speech.node");
  const signal = AbortSignal.any([t.signal, AbortSignal.timeout(55_000)]);

  let sourceSamples = 0;
  const provider: TtsProvider = {
    async *synthesize(text, request) {
      const response = await post(speak, key, JSON.stringify({ text }), request);
      const pcm = Buffer.from(await response.arrayBuffer());
      assert.ok(pcm.length > 0 && pcm.length % 2 === 0, "Expected raw PCM16 samples");
      assert.ok(!(pcm.toString("ascii", 0, 4) === "RIFF" && pcm.toString("ascii", 8, 12) === "WAVE"), "Unexpected WAV header");
      const samples = Int16Array.from({ length: pcm.length / 2 }, (_, i) => pcm.readInt16LE(i * 2));
      sourceSamples = samples.length;
      yield { samples, sampleRateHz: 24000, startSample: 0 };
    },
  };

  let playbackSamples = 0;
  const audio = synthesizeSpeech(provider, phrase, signal);
  const playback = framePlaybackAudio(addon, audio, signal);
  async function* playbackFrames() {
    for await (const frame of playback) {
      assert.equal(frame.sampleRateHz, 48000);
      assert.equal(frame.startSample, playbackSamples);
      playbackSamples += frame.samples.length;
      yield frame.samples;
    }
  }

  let inputSamples = 0;
  const input: Buffer[] = [];
  for await (const frame of frameSpeechAudio(addon, playbackFrames(), signal)) {
    assert.equal(frame.sampleRateHz, 16000);
    assert.equal(frame.startSample, inputSamples);
    const pcm = Buffer.alloc(frame.samples.length * 2);
    for (const [i, sample] of frame.samples.entries()) pcm.writeInt16LE(sample, i * 2);
    input.push(pcm);
    inputSamples += frame.samples.length;
  }
  assert.equal(playbackSamples, sourceSamples * 2);
  assert.ok(inputSamples > 0 && Math.abs(inputSamples - playbackSamples / 3) <= 1);

  const response = await post(listen, key, Buffer.concat(input), signal);
  const result = await response.json().catch(() => { throw new Error("Invalid Deepgram listen JSON"); }) as {
    results?: { channels?: { alternatives?: { transcript?: string }[] }[] };
  } | null;
  const transcript = result?.results?.channels?.[0]?.alternatives?.[0]?.transcript;
  function words(text: string) { return text.toLowerCase().match(/[a-z]+/g)?.join(" "); }
  assert.ok(typeof transcript === "string" && words(transcript) === words(phrase), "Recognized words differ from the test phrase");
  t.diagnostic(`${sourceSamples} source samples, ${playbackSamples} playback samples, ${inputSamples} recognition samples`);
});
