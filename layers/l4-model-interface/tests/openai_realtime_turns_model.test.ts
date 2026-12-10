import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";
import { setTimeout as wait } from "node:timers/promises";
import type { RealtimeEvent } from "@meili/model-interface";
import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";

const rate = 24_000;
const digits = ["zero", "one", "two", "three", "four", "five", "six", "seven", "eight", "nine"];

async function speech(name: string): Promise<Int16Array> {
  const bytes = await readFile(new URL(`./fixtures/${name}.s16le`, import.meta.url));
  assert.ok(bytes.length > 3_200 && bytes.length % 2 === 0, `invalid PCM fixture: ${name}`);
  return Int16Array.from({ length: bytes.length / 2 }, (_, i) => bytes.readInt16LE(i * 2));
}

async function checkSpokenReply(events: AsyncIterable<RealtimeEvent>, expectedDigits: string) {
  let transcript = "";
  let samples = 0;
  let energy = 0;
  for await (const event of events) {
    if (event.type === "text") {
      transcript += event.text;
      continue;
    }
    assert.equal(event.chunk.sampleRateHz, rate);
    assert.equal(event.chunk.startSample, samples);
    for (const value of event.chunk.samples) energy += value * value;
    samples += event.chunk.samples.length;
  }
  const actualDigits = transcript.toLowerCase().replace(/[a-z]+/g, token => {
    const digit = digits.indexOf(token);
    return digit < 0 ? token : String(digit);
  }).replace(/[\s.,!?–—-]/g, "");
  assert.equal(actualDigits, expectedDigits, `unexpected reply: ${transcript}`);
  assert.ok(samples >= rate / 10 && Math.sqrt(energy / samples) > 20, "expected a non-silent spoken reply");
  return samples;
}

// LiveKit tests use the same session for consecutive replies and request a long answer
// before interrupting. This live check also verifies the playback offset and server status.
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L174-L183
// https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_realtime/test_realtime.py#L322-L336
test("gpt-realtime-mini remembers a spoken turn, cancels a live reply and answers again on the same session",
  { timeout: 100_000 }, async t => {
    const apiKey = process.env.OPENAI_API_KEY;
    const addonPath = process.env.MEILI_SPEECH_ADDON;
    assert.ok(apiKey, "Set OPENAI_API_KEY for the live multi-turn test");
    assert.ok(addonPath, "Set MEILI_SPEECH_ADDON to the built meili_speech.node");
    const [code, recall, count] = await Promise.all([
      speech("seven-four-two"), speech("middle-digit"), speech("count-to-fifty"),
    ]);
    const provider = createOpenAiRealtimeProvider({
      apiKey, addonPath, model: "gpt-realtime-mini",
      instructions: "Speak English. When given digits, repeat just those digits one by one. " +
        "When asked about a previous digit, answer with only that digit. Follow a request to count aloud slowly.",
    });
    const signal = AbortSignal.any([t.signal, AbortSignal.timeout(90_000)]);
    const session = await provider.openConversation(signal);
    const replyIds = new Set<string>();
    async function say(input: Int16Array) {
      for (let startSample = 0; startSample < input.length; startSample += 320) {
        signal.throwIfAborted();
        await session.appendAudio({ startSample, sampleRateHz: 16000, samples: input.subarray(startSample, startSample + 320) });
      }
      const reply = await session.commit();
      assert.ok(reply.id && !replyIds.has(reply.id), "each turn must have a fresh server response ID");
      replyIds.add(reply.id);
      return reply;
    }

    try {
      const first = await checkSpokenReply((await say(code)).events, "742");
      // The second fixture asks for the middle digit, without stating the number again.
      const second = await checkSpokenReply((await say(recall)).events, "4");
      t.diagnostic(`turns 1–2: heard 742 and recalled 4; ${first} and ${second} output samples`);

      const longReply = await say(count);
      const reader = longReply.events[Symbol.asyncIterator]();
      let played = 0;
      let energy = 0;
      // A paced software sink consumes a prefix and discards the unplayed part of the delta.
      while (played < rate / 25 || Math.sqrt(energy / played) <= 20) {
        const item = await reader.next();
        assert.ok(!item.done, "counting finished before we could interrupt audible playback");
        if (item.value.type !== "audio") continue;
        const chunk = item.value.chunk;
        assert.equal(chunk.sampleRateHz, rate);
        assert.equal(chunk.startSample, played);
        let consumed = 0;
        for (const sample of chunk.samples) {
          energy += sample * sample;
          consumed++;
          if (played + consumed >= rate / 25 && Math.sqrt(energy / (played + consumed)) > 20) break;
        }
        await wait(Math.ceil(consumed * 1000 / rate), undefined, { signal });
        played += consumed;
      }
      const interrupted = await longReply.interrupt(played);
      assert.equal(interrupted.status, "cancelled", "the server must cancel an in-flight response");
      assert.equal(interrupted.audioEndMs, Math.floor(played * 1000 / rate));
      assert.equal((await reader.next()).done, true, "queued or late audio escaped the interrupted reply");
      t.diagnostic(`turn 3: server cancelled, confirmed truncation at ${interrupted.audioEndMs} ms (${played} samples)`);

      const fourth = await checkSpokenReply((await say(code)).events, "742");
      assert.equal(replyIds.size, 4);
      t.diagnostic(`turn 4: heard 742 after interruption; ${fourth} output samples`);
    } finally {
      await session.close();
    }
  });
