import assert from "node:assert/strict";
import { execFile, spawn } from "node:child_process";
import { readFile } from "node:fs/promises";
import { setTimeout as delay } from "node:timers/promises";
import { promisify } from "node:util";
import type { RealtimeConversation } from "@meili/model-interface";
import { runAlsaVoiceConversation, type VoiceEvent } from "../src/index.ts";

const execute = promisify(execFile);

export function setting(name: string) {
  const value = process.env[name];
  assert.ok(value, `Set ${name} for the isolated voice device test`);
  return value;
}

export function fixture(name: string) {
  return readFile(new URL(`../../l4-model-interface/tests/fixtures/${name}.s16le`, import.meta.url));
}

/** Score the spoken numbers independently of introductory prose. */
export function normalizedSpokenDigits(transcript: string) {
  const text = transcript.toLowerCase().replace(/\bone by one\b/g, "");
  if (/\b(?:not|no|never|or|instead|wrong|incorrect)\b|n['’]t\b|\?/.test(text)) return "";
  const numbers = text.match(/\d+|\b(?:zero|one|two|three|four|five|six|seven|eight|nine|ten|eleven|twelve|(?:thir|four|fif|six|seven|eigh|nine)teen|(?:twen|thir|for|fif|six|seven|eigh|nine)ty|hundred|thousand|million)\b/g) ?? [];
  const digitWords: Record<string, string> = { seven: "7", four: "4", two: "2" };
  return numbers.map(token => digitWords[token] ?? token).join("");
}

function pulseEnvironment() {
  const { OPENAI_API_KEY: _unused, ...env } = process.env;
  return env;
}

function inject(input: Buffer, sink: string, signal: AbortSignal) {
  const command = execute("pacat", ["--playback", "--raw", "--format=s16le", "--rate=16000", "--channels=1",
    "--latency-msec=20", "--process-time-msec=10", `--device=${sink}`], { signal, env: pulseEnvironment() });
  // Padded silence lets the real microphone/VAD observe the end of each utterance.
  command.child.stdin!.on("error", () => {}); // The process result reports device errors.
  command.child.stdin!.end(Buffer.concat([input, Buffer.alloc(16_000)]));
  return command;
}

async function microphoneConnected(sink: string, signal: AbortSignal) {
  const options = { signal, env: pulseEnvironment() };
  const { stdout } = await execute("pactl", ["list", "short", "sources"], options);
  const sourceId = stdout.split("\n").map(line => line.split("\t")).find(row => row[1] === sink + ".monitor")?.[0];
  assert.ok(sourceId, `monitor for virtual microphone ${sink} missing`);
  while (true) {
    const captures = await execute("pactl", ["list", "short", "source-outputs"], options);
    if (captures.stdout.split("\n").some(line => line.split("\t")[1] === sourceId)) return;
    await delay(20, undefined, { signal });
  }
}

/** Wait for sound on the speaker's monitor before allowing the interrupting user to speak. */
function speakerIsAudible(source: string, signal: AbortSignal) {
  return new Promise<void>((resolve, reject) => {
    const recorder = spawn("pacat", ["--record", "--raw", "--format=s16le", "--rate=24000", "--channels=1",
      "--latency-msec=20", "--process-time-msec=10", `--device=${source}`], {
      signal, env: pulseEnvironment(), stdio: ["ignore", "pipe", "pipe"],
    });
    let heard = false;
    let errorText = "";
    recorder.stderr.setEncoding("utf8").on("data", (text: string) => { errorText += text; });
    recorder.on("error", reject);
    let oddByte: Buffer = Buffer.alloc(0);
    recorder.stdout.on("data", (data: Buffer) => {
      if (heard) return;
      const bytes = oddByte.length ? Buffer.concat([oddByte, data]) : data;
      const length = Math.floor(bytes.length / 2);
      oddByte = bytes.subarray(length * 2);
      let energy = 0;
      for (let i = 0; i < length; i++) energy += bytes.readInt16LE(i * 2) ** 2;
      if (length && Math.sqrt(energy / length) > 64) {
        heard = true;
        recorder.kill();
        resolve();
      }
    });
    recorder.on("close", () => {
      if (!heard) reject(new Error(`Speaker monitor closed before audible playback: ${errorText}`));
    });
  });
}

export async function runDeviceScenario(openSession: (signal: AbortSignal) => Promise<RealtimeConversation>, signal: AbortSignal) {
  const addon = setting("MEILI_SPEECH_ADDON");
  const input = setting("MEILI_TEST_MIC_DEVICE");
  const output = setting("MEILI_TEST_SPEAKER_DEVICE");
  const sink = setting("MEILI_TEST_MIC_SINK");
  const monitor = setting("MEILI_TEST_SPEAKER_MONITOR");
  const [count, digits] = await Promise.all([fixture("count-to-fifty"), fixture("seven-four-two")]);
  const stop = new AbortController();
  const active = AbortSignal.any([signal, stop.signal]);
  const events: VoiceEvent[] = [];
  const submitted = new Map<string, number>();
  const energy = new Map<string, number>();
  const finished = new Error("second reply finished");
  let opens = 0;
  const audible = speakerIsAudible(monitor, active);
  const run = runAlsaVoiceConversation({
    addonPath: addon, microphoneDevice: input, speakerDevice: output,
    provider: { async openConversation(request) {
      opens++;
      const session = await openSession(request);
      return {
        appendAudio: chunk => session.appendAudio(chunk),
        close: () => session.close(),
        async commit() {
          const reply = await session.commit();
          return { id: reply.id, interrupt: played => reply.interrupt(played), events: (async function* () {
            for await (const event of reply.events) {
              if (event.type === "audio") {
                const { startSample, samples } = event.chunk;
                assert.equal(startSample, submitted.get(reply.id) ?? 0);
                submitted.set(reply.id, startSample + samples.length);
                let total = energy.get(reply.id) ?? 0;
                for (const sample of samples) total += sample * sample;
                energy.set(reply.id, total);
              }
              yield event;
            }
          })() };
        },
      };
    } },
    onEvent(event) {
      events.push(event);
      if (event.type === "reply_finished") stop.abort(finished);
    },
  }, active);
  const firstInput = microphoneConnected(sink, active).then(() => inject(count, sink, active));
  const secondInput = audible.then(() => inject(digits, sink, active));
  try {
    const ignoreCompletedInjection = (cause: unknown) => {
      if (cause instanceof Error && cause.name === "AbortError" && active.reason === finished) return;
      throw cause;
    };
    await Promise.all([
      run.catch(reason => { if (reason !== finished) throw reason; }),
      firstInput.catch(ignoreCompletedInjection), secondInput.catch(ignoreCompletedInjection),
    ]);
  } finally {
    stop.abort();
  }

  const replies = events.flatMap(e => e.type === "reply_started" ? [e.replyId] : []);
  assert.equal(opens, 1);
  assert.equal(replies.length, 2, "expected exactly two replies from the microphone");
  assert.equal(events.filter(e => e.type === "speech_start").length, 2);
  assert.equal(events.filter(e => e.type === "speech_end").length, 2);
  const [firstId, secondId] = replies;
  assert.notEqual(firstId, secondId);
  const interruptions = events.filter(e => e.type === "interrupted");
  assert.equal(interruptions.length, 1, "VAD should interrupt precisely the first reply");
  const interruption = interruptions[0];
  assert.equal(interruption.replyId, firstId);
  assert.equal(interruption.status, "cancelled", "the first reply was still generating at speech onset");
  assert.ok(interruption.playedSamples > 0 && interruption.playedSamples < submitted.get(firstId)!,
    `playback cursor ${interruption.playedSamples} must exclude unplayed data from ${submitted.get(firstId)} submitted samples`);
  assert.equal(interruption.audioEndMs, Math.floor(interruption.playedSamples / 24));
  assert.deepEqual(events.flatMap(e => e.type === "reply_finished" ? [e.replyId] : []), [secondId]);
  assert.ok(submitted.get(secondId)! >= 2400 && Math.sqrt(energy.get(secondId)! / submitted.get(secondId)!) > 20,
    "the second reply must contain at least 100 ms of non-silent audio");
  const transcript = events.flatMap(e => e.type === "text" && e.replyId === secondId ? [e.text] : []).join("");
  const normalized = normalizedSpokenDigits(transcript);
  assert.equal(normalized, "742", `unexpected response to the interrupting utterance: ${transcript}`);
  return { ...interruption, submitted: submitted.get(firstId)!, secondSamples: submitted.get(secondId)!, digits: normalized };
}
