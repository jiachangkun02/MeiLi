import assert from "node:assert/strict";
import { once } from "node:events";
import { createServer, type IncomingMessage, type ServerResponse } from "node:http";
import { type AddressInfo } from "node:net";
import test, { type TestContext } from "node:test";
import { LlmError, type ChatMessage, type LlmProvider } from "@meili/model-interface";
import { createChatCompletionsProvider } from "@meili/model-interface/chat-completions";

const timeout = { timeout: 5000 };
const messages: readonly ChatMessage[] = [
  { role: "system", content: "Answer briefly." },
  { role: "user", content: "One?" },
  { role: "assistant", content: "一" },
  { role: "user", content: "Two?" },
];

async function peer(t: TestContext, apiKey?: string, authScheme?: "Bearer" | "Token") {
  const server = createServer();
  server.listen(0, "127.0.0.1");
  await once(server, "listening");
  t.after(() => new Promise<void>((resolve, reject) => {
    server.close(error => error ? reject(error) : resolve());
    server.closeAllConnections();
  }));
  const { port } = server.address() as AddressInfo;
  const provider: LlmProvider = createChatCompletionsProvider({
    endpoint: `http://127.0.0.1:${port}/v1/chat/completions`, model: "local-model", apiKey, authScheme,
  });
  function nextRequest(): Promise<{ req: IncomingMessage; res: ServerResponse }> {
    return new Promise(resolve => server.once("request", (req, res) => resolve({ req, res })));
  }
  return { provider, nextRequest, request: nextRequest() };
}

function chunk(delta: object, finish_reason: string | null = null) {
  return "data: " + JSON.stringify({ choices: [{ index: 0, delta, finish_reason }] }) + "\r\n\r\n";
}

test("streams before the server finishes and preserves multi-turn messages and split UTF-8", timeout, async t => {
  const { provider, request } = await peer(t);
  const iterator = provider.generate(messages, new AbortController().signal)[Symbol.asyncIterator]();
  const first = iterator.next();
  const { req, res } = await request;
  const body: Buffer[] = [];
  for await (const piece of req) body.push(piece);
  const sent = JSON.parse(Buffer.concat(body).toString());
  assert.equal(req.method, "POST");
  assert.equal(req.url, "/v1/chat/completions");
  assert.equal(req.headers.authorization, undefined);
  assert.equal(sent.model, "local-model");
  assert.equal(sent.stream, true);
  assert.deepEqual(sent.messages, messages);

  res.writeHead(200, { "Content-Type": "text/event-stream; charset=utf-8" });
  const secondFrame = Buffer.from(chunk({ content: "界" }, "stop"));
  const split = secondFrame.indexOf(Buffer.from("界")) + 1;
  res.write(Buffer.concat([
    Buffer.from(": heartbeat\r\n\r\ndata: {\"choices\":[],\"usage\":{\"total_tokens\":2}}\r\n\r\n"
      + chunk({ role: "assistant" }) + chunk({ content: "你 " })),
    secondFrame.subarray(0, split),
  ]));
  assert.deepEqual(await first, { done: false, value: { type: "text", text: "你 " } });
  res.end(Buffer.concat([secondFrame.subarray(split), Buffer.from("data: [DONE]\r\n\r\n")]));
  assert.deepEqual(await iterator.next(), { done: false, value: { type: "text", text: "界" } });
  assert.deepEqual(await iterator.next(), { done: false, value: { type: "finish", reason: "stop" } });
  assert.equal((await iterator.next()).done, true);
});

for (const reason of ["length", "content_filter"] as const) {
  test(`keeps the ${reason} finish reason even when no text was generated`, timeout, async t => {
    const scheme = reason === "length" ? "Token" : undefined;
    const { provider, request } = await peer(t, "fixture-token", scheme);
    const output = Array.fromAsync(provider.generate(messages, new AbortController().signal));
    const { req, res } = await request;
    assert.equal(req.headers.authorization, `${scheme ?? "Bearer"} fixture-token`);
    assert.equal(req.url, "/v1/chat/completions");
    res.writeHead(200, { "Content-Type": "text/event-stream" });
    const disconnected = once(res, "close");
    res.write(chunk({}, reason));
    assert.deepEqual(await output, [{ type: "finish", reason }]);
    await disconnected;
  });
}

test("breaking after one text delta closes the live response without aborting the caller", timeout, async t => {
  const { provider, request } = await peer(t);
  const controller = new AbortController();
  const received = (async () => {
    for await (const event of provider.generate(messages, controller.signal)) return event;
    assert.fail("expected a text event");
  })();
  const { res } = await request;
  const disconnected = once(res, "close");
  res.writeHead(200, { "Content-Type": "text/event-stream" });
  res.write(chunk({ content: "first" }));
  assert.deepEqual(await received, { type: "text", text: "first" });
  await disconnected;
  assert.equal(controller.signal.aborted, false);
});

test("aborting a pending read preserves the caller's reason and closes the response", timeout, async t => {
  const { provider, request } = await peer(t);
  const controller = new AbortController();
  const iterator = provider.generate(messages, controller.signal)[Symbol.asyncIterator]();
  const first = iterator.next();
  const { res } = await request;
  const disconnected = once(res, "close");
  res.writeHead(200, { "Content-Type": "text/event-stream" });
  res.write(chunk({ content: "heard" }));
  assert.deepEqual((await first).value, { type: "text", text: "heard" });
  const reason = { interrupted: true };
  const rejected = assert.rejects(iterator.next(), error => error === reason);
  controller.abort(reason);
  await rejected;
  await disconnected;
});

test("a transport failure after some text rejects instead of silently finishing the reply", timeout, async t => {
  const { provider, request } = await peer(t);
  const iterator = provider.generate(messages, new AbortController().signal)[Symbol.asyncIterator]();
  const first = iterator.next();
  const { res } = await request;
  res.writeHead(200, { "Content-Type": "text/event-stream" });
  res.write(chunk({ content: "prefix" }));
  assert.deepEqual((await first).value, { type: "text", text: "prefix" });
  const failure = assert.rejects(iterator.next(), error => error instanceof LlmError && error.code === "connection_failed");
  res.destroy();
  await failure;
});

for (const [caseName, data] of [
  ["clean HTTP EOF before any finish reason", chunk({ role: "assistant" })],
  ["DONE marker without a finish reason", "data: [DONE]\n\n"],
  ["malformed event JSON", "data: {\n\n" + chunk({}, "stop") + "data: [DONE]\n\n"],
  ["a tool call in a text-only reply", chunk({ tool_calls: [{ index: 0, function: { name: "example" } }] }) + chunk({}, "stop") + "data: [DONE]\n\n"],
] as const) {
  test(`reports a protocol error for ${caseName}`, timeout, async t => {
    const { provider, request } = await peer(t);
    const failure = assert.rejects(
      Array.fromAsync(provider.generate(messages, new AbortController().signal)),
      error => error instanceof LlmError && error.code === "protocol_error",
    );
    const { res } = await request;
    res.writeHead(200, { "Content-Type": "text/event-stream" });
    res.end(data);
    await failure;
  });
}

test("an HTTP rejection exposes its status through the public LLM error", timeout, async t => {
  const { provider, request } = await peer(t);
  const failure = assert.rejects(
    Array.fromAsync(provider.generate(messages, new AbortController().signal)),
    error => error instanceof LlmError && error.code === "provider_error" && error.status === 429,
  );
  const { res } = await request;
  res.writeHead(429, { "Content-Type": "application/json" });
  res.end(JSON.stringify({ error: { message: "fixture rate limit" } }));
  await failure;
});

test("cancelling one of two simultaneous streams leaves the other stream readable", timeout, async t => {
  const { provider, request, nextRequest } = await peer(t);
  const stop = new AbortController();
  const cancelled = provider.generate(messages, stop.signal)[Symbol.asyncIterator]();
  const first = cancelled.next();
  const { res: cancelledResponse } = await request;
  const disconnected = once(cancelledResponse, "close");
  cancelledResponse.writeHead(200, { "Content-Type": "text/event-stream" });
  cancelledResponse.write(chunk({ content: "one" }));
  assert.deepEqual((await first).value, { type: "text", text: "one" });

  const secondRequest = nextRequest();
  const active = provider.generate(messages, new AbortController().signal)[Symbol.asyncIterator]();
  const second = active.next();
  const { res: activeResponse } = await secondRequest;
  activeResponse.writeHead(200, { "Content-Type": "text/event-stream" });
  activeResponse.write(chunk({ content: "two" }));
  assert.deepEqual((await second).value, { type: "text", text: "two" });

  const reason = new Error("cancel only the first request");
  stop.abort(reason);
  // The first consumer is suspended at yield. Closing the network stream must
  // work even before it asks for another event.
  await disconnected;
  await assert.rejects(cancelled.next(), error => error === reason);
  activeResponse.end(chunk({ content: " more" }, "stop") + "data: [DONE]\n\n");
  assert.deepEqual((await active.next()).value, { type: "text", text: " more" });
  assert.deepEqual((await active.next()).value, { type: "finish", reason: "stop" });
  assert.equal((await active.next()).done, true);
});

test("releases a completed request while the caller is consuming the last text", timeout, async t => {
  const { provider, request } = await peer(t);
  const iterator = provider.generate(messages, new AbortController().signal)[Symbol.asyncIterator]();
  const first = iterator.next();
  const { res } = await request;
  const closed = once(res, "close", { signal: AbortSignal.timeout(2000) });
  res.writeHead(200, { "Content-Type": "text/event-stream" });
  res.write(chunk({ content: "last" }, "stop"));

  assert.deepEqual(await first, { done: false, value: { type: "text", text: "last" } });
  await closed;
  assert.deepEqual(await iterator.next(), { done: false, value: { type: "finish", reason: "stop" } });
  assert.equal((await iterator.next()).done, true);
});
