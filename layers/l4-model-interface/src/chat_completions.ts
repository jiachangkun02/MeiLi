import { EventSourceParserStream, ParseError } from "eventsource-parser/stream";
import type { EventSourceMessage } from "eventsource-parser/stream";
import type { ReadableStreamDefaultReader } from "node:stream/web";
import { LlmError, type ChatMessage, type LlmEvent, type LlmFinishReason, type LlmProvider } from "./llm.ts";

export interface ChatCompletionsOptions {
  readonly endpoint: string;
  readonly model: string;
  readonly apiKey?: string;
  readonly authScheme?: "Bearer" | "Token";
}

function isObject(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}

function decodeChunk(data: string): { text?: string; finish?: LlmFinishReason } {
  if (data === "[DONE]") throw new LlmError("protocol_error", "Stream ended without a finish reason");
  let chunk: unknown;
  try {
    chunk = JSON.parse(data);
  } catch (cause) {
    throw new LlmError("protocol_error", "Invalid JSON in completion stream", { cause });
  }
  if (!isObject(chunk)) throw new LlmError("protocol_error", "Expected a completion chunk");
  if (chunk.error != null) throw new LlmError("provider_error", "Provider reported a streaming error");
  const choices = chunk.choices;
  if (Array.isArray(choices) && choices.length === 0 && isObject(chunk.usage)) return {};
  if (!Array.isArray(choices) || choices.length !== 1 || !isObject(choices[0])) {
    throw new LlmError("protocol_error", "Expected exactly one completion choice");
  }
  const { index, delta, finish_reason: reason } = choices[0];
  if (index !== 0 || !isObject(delta)) throw new LlmError("protocol_error", "Invalid completion choice");
  if (delta.tool_calls != null || delta.function_call != null || delta.refusal != null) {
    throw new LlmError("protocol_error", "Expected a text completion");
  }
  const text = delta.content;
  if (text != null && typeof text !== "string") throw new LlmError("protocol_error", "Invalid text delta");
  if (reason != null && reason !== "stop" && reason !== "length" && reason !== "content_filter") {
    throw new LlmError("protocol_error", "Unsupported finish reason");
  }
  return { text: text ?? undefined, finish: reason ?? undefined };
}

export function createChatCompletionsProvider(options: ChatCompletionsOptions): LlmProvider {
  const { model, apiKey, authScheme = "Bearer" } = options;
  const endpoint = new URL(options.endpoint);
  if (endpoint.protocol !== "http:" && endpoint.protocol !== "https:") throw new TypeError("Expected an HTTP(S) endpoint");
  if (!model.trim()) throw new TypeError("Expected a nonblank model name");

  return {
    async *generate(messages: readonly ChatMessage[], signal: AbortSignal): AsyncGenerator<LlmEvent> {
      signal.throwIfAborted();
      if (!Array.isArray(messages) || messages.length === 0) throw new TypeError("Expected chat messages");
      const history = messages.map(({ role, content }) => {
        if ((role !== "system" && role !== "user" && role !== "assistant") || typeof content !== "string") {
          throw new TypeError("Expected a text chat message");
        }
        return { role, content };
      });
      const stop = new AbortController();
      let reader: ReadableStreamDefaultReader<EventSourceMessage> | undefined;
      try {
        const response = await fetch(endpoint, {
          method: "POST",
          redirect: "error",
          headers: {
            "content-type": "application/json",
            accept: "text/event-stream",
            ...(apiKey ? { authorization: `${authScheme} ${apiKey}` } : {}),
          },
          body: JSON.stringify({ model, messages: history, stream: true }),
          signal: AbortSignal.any([signal, stop.signal]),
        });
        if (!response.ok) {
          throw new LlmError("provider_error", `Completion endpoint returned HTTP ${response.status}`, { status: response.status });
        }
        if (!response.body || response.headers.get("content-type")?.split(";")[0].trim().toLowerCase() !== "text/event-stream") {
          throw new LlmError("protocol_error", "Expected a text/event-stream response");
        }
        reader = response.body.pipeThrough(new TextDecoderStream())
          .pipeThrough(new EventSourceParserStream({ maxBufferSize: 1024 * 1024 })).getReader();
        while (true) {
          const item = await reader.read();
          signal.throwIfAborted();
          if (item.done) throw new LlmError("protocol_error", "Completion response ended without a finish reason");
          if (item.value.event === "error") throw new LlmError("provider_error", "Provider reported a streaming error");
          const { text, finish } = decodeChunk(item.value.data);
          if (finish) stop.abort();
          if (text) yield { type: "text", text };
          if (finish) {
            signal.throwIfAborted();
            yield { type: "finish", reason: finish };
            return;
          }
        }
      } catch (cause) {
        signal.throwIfAborted();
        if (cause instanceof LlmError) throw cause;
        if (cause instanceof ParseError) throw new LlmError("protocol_error", "Invalid completion event stream", { cause });
        throw new LlmError("connection_failed", "Completion connection failed", { cause });
      } finally {
        stop.abort();
        reader?.releaseLock();
      }
    },
  };
}
