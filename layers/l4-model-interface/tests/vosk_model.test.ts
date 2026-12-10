import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";
import { frameSpeechAudio } from "../../../bindings/node/speech_audio.ts";
import { VoskAsrProvider } from "../src/vosk.ts";

test("the local Vosk model transcribes the official spoken digit recording through L3", { timeout: 60_000 }, async () => {
  const { MEILI_VOSK_URL: url, MEILI_SPEECH_ADDON: addon, MEILI_REFERENCE_PCM48: path } = process.env;
  assert.ok(url && addon && path, "Set MEILI_VOSK_URL, MEILI_SPEECH_ADDON and MEILI_REFERENCE_PCM48");
  const raw = await readFile(path);
  assert.equal(raw.length % 2, 0);
  const pcm = new Int16Array(raw.length / 2);
  for (let i = 0; i < pcm.length; ++i) pcm[i] = raw.readInt16LE(i * 2);
  async function* source() {
    for (let offset = 0; offset < pcm.length; offset += 960) yield pcm.subarray(offset, offset + 960);
  }
  const signal = AbortSignal.timeout(55_000);
  const provider = new VoskAsrProvider(url);
  const events = await Array.fromAsync(provider.transcribe(frameSpeechAudio(addon, source(), signal), signal));
  assert.ok(events.some(event => event.type === "partial" && event.text.trim().length > 0));
  const words = events.filter(event => event.type === "final").map(event => event.text).join(" ");
  assert.match(words, /^one zero zero zero one\b/);
  assert.match(words, /\bzero one eight zero three$/);
});
