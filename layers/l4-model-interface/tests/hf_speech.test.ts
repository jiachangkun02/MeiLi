import assert from "node:assert/strict";
import { execFile } from "node:child_process";
import { readFile } from "node:fs/promises";
import test from "node:test";
import { promisify } from "node:util";
import { framePlaybackAudio, frameSpeechAudio } from "../../../bindings/node/speech_audio.ts";
import { synthesizeSpeech, type TtsProvider } from "@meili/model-interface";
import { VoskAsrProvider } from "@meili/model-interface/vosk";

const run = promisify(execFile);

function setting(name: string): string {
  const value = process.env[name];
  assert.ok(value, `Set ${name} for the optional Hugging Face speech test`);
  return value;
}

function words(text: string) {
  return text.toLowerCase().replace(/[.!?,]/g, "").trim().split(/\s+/);
}

// LiveKit test_tts.py checks the synthesized format and sends audio to an independent
// recognizer. The VideoSDK RTC dependency's test_opus.py checks its output sample clock.
for (const text of ["One two three four five.", "Six seven eight nine."]) {
  test(`local Piper → native playback → Vosk transcribes "${text}"`, { timeout: 120_000 }, async t => {
    const addon = setting("MEILI_SPEECH_ADDON");
    const model = setting("MEILI_PIPER_MODEL");
    const python = setting("MEILI_PIPER_PYTHON");
    const recognizer = new VoskAsrProvider(setting("MEILI_VOSK_URL"));
    const config = JSON.parse(await readFile(model + ".json", "utf8"));
    assert.equal(config.audio.sample_rate, 22050);
    const signal = AbortSignal.any([t.signal, AbortSignal.timeout(110_000)]);
    let synthesizedSamples = 0;
    const provider: TtsProvider = {
      async *synthesize(utterance, request) {
        const { stdout } = await run(python, [
          "-m", "piper", "--model", model, "--output-raw",
          "--noise-scale", "0", "--noise-w-scale", "0", utterance,
        ], { encoding: "buffer", signal: request, maxBuffer: 4 * 1024 * 1024 });
        assert.ok(stdout.length > 0 && stdout.length % 2 === 0, "expected signed 16-bit PCM");
        const samples = Int16Array.from({ length: stdout.length / 2 }, (_, i) => stdout.readInt16LE(2 * i));
        synthesizedSamples = samples.length;
        for (let i = 0; i < samples.length; i += 701) {
          yield { samples: samples.subarray(i, i + 701), startSample: i, sampleRateHz: config.audio.sample_rate };
        }
      },
    };
    let playedSamples = 0;
    async function* playback() {
      let previousLength: number | undefined;
      const audio = synthesizeSpeech(provider, text, signal);
      for await (const frame of framePlaybackAudio(addon, audio, signal)) {
        assert.equal(frame.sampleRateHz, 48000);
        assert.equal(frame.startSample, playedSamples);
        if (previousLength !== undefined) assert.equal(previousLength, 960);
        assert.ok(frame.samples.length > 0 && frame.samples.length <= 960);
        previousLength = frame.samples.length;
        playedSamples += frame.samples.length;
        yield frame.samples;
      }
    }
    const events = recognizer.transcribe(frameSpeechAudio(addon, playback(), signal), signal);
    const finals: string[] = [];
    for await (const event of events) {
      if (event.type === "final") finals.push(event.text);
    }
    assert.ok(synthesizedSamples > 0);
    assert.ok(Math.abs(playedSamples - synthesizedSamples * 48000 / config.audio.sample_rate) <= 1);
    const transcript = finals.join(" ");
    assert.deepEqual(words(transcript), words(text));
    t.diagnostic(`${synthesizedSamples} source samples, ${playedSamples} playback samples, "${transcript}"`);
  });
}
