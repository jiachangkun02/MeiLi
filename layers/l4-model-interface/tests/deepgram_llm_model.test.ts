import assert from "node:assert/strict";
import test from "node:test";
import { createChatCompletionsProvider } from "@meili/model-interface/chat-completions";

test("Deepgram Think-Fast delivers text and a stop event", { timeout: 30_000 }, async t => {
  const apiKey = process.env.DEEPGRAM_API_KEY;
  assert.ok(apiKey, "Set DEEPGRAM_API_KEY for this optional Deepgram test");
  const provider = createChatCompletionsProvider({
    endpoint: "https://agent.deepgram.com/v1/think",
    model: "think-fast",
    authScheme: "Token",
    apiKey,
  });
  let text = "";
  let finished = false;
  for await (const event of provider.generate(
    [{ role: "user", content: "Reply with the single word hello." }],
    AbortSignal.any([t.signal, AbortSignal.timeout(25_000)]),
  )) {
    assert.equal(finished, false);
    if (event.type === "text") text += event.text;
    else {
      assert.equal(event.reason, "stop");
      finished = true;
    }
  }
  assert.ok(finished && /\bhello\b/i.test(text), "expected a greeting and a finish event");
});
