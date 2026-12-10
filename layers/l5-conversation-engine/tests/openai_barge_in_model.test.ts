import { createOpenAiRealtimeProvider } from "@meili/model-interface/openai-realtime";
import test from "node:test";
import { runDeviceScenario, setting } from "./voice_device_scenario.ts";

// This opt-in test sends the same two synthetic microphone utterances to OpenAI.
test("gpt-realtime-mini stops its audible count on microphone speech and answers that speech", { timeout: 90_000 }, async t => {
  const provider = createOpenAiRealtimeProvider({
    apiKey: setting("OPENAI_API_KEY"), addonPath: setting("MEILI_SPEECH_ADDON"), model: "gpt-realtime-mini",
    instructions: "Speak English. When asked to count aloud, count slowly, one number at a time, " +
      "all the way to the requested number. When given digits, repeat only those digits one by one in the same order.",
  });
  const result = await runDeviceScenario(signal => provider.openConversation(signal),
    AbortSignal.any([t.signal, AbortSignal.timeout(80_000)]));
  t.diagnostic(`VAD interrupted active playout: ${result.playedSamples}/${result.submitted} samples, OpenAI ${result.status} at ${result.audioEndMs} ms; following reply ${result.digits}, ${result.secondSamples} audio samples`);
});
