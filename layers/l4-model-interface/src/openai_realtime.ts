import { addAbortListener } from "node:events";
import { ReadableStream, WritableStream } from "node:stream/web";
import { isInt16Array } from "node:util/types";
import WebSocket from "ws";
import { createRealtimeInputFramer } from "../../../bindings/node/speech_audio.ts";
import type { PcmChunk } from "./asr.ts";
import type { RealtimeConversation, RealtimeEvent, RealtimeInterruption, RealtimeProvider, RealtimeReply } from "./realtime.ts";

export interface OpenAiRealtimeOptions {
  readonly apiKey: string;
  readonly addonPath: string;
  readonly instructions?: string;
  readonly model?: string;
  /** Override with a loopback WebSocket endpoint for local protocol tests. */
  readonly endpoint?: string;
}

export class OpenAiRealtimeError extends Error {
  readonly code: "connection_failed" | "protocol_error" | "provider_error";

  constructor(code: OpenAiRealtimeError["code"], message: string) {
    super(message);
    this.name = "OpenAiRealtimeError";
    this.code = code;
  }
}

const format = { type: "audio/pcm", rate: 24000 };
const maxQueueBytes = 1024 * 1024;
// Include actionable provider codes in diagnostics. Free-form error text can echo a credential.
const diagnosticCodes = new Set([
  "invalid_api_key", "insufficient_quota", "credit_balance_exhausted", "model_not_found",
  "rate_limit_exceeded", "server_error", "invalid_request_error", "input_audio_buffer_commit_empty",
]);

function object(value: unknown): value is Record<string, unknown> {
  return value !== null && typeof value === "object" && !Array.isArray(value);
}

function providerFailure(summary: string, error: unknown): OpenAiRealtimeError {
  const code = object(error) && [error.code, error.type].find(
    value => typeof value === "string" && diagnosticCodes.has(value),
  );
  return new OpenAiRealtimeError("provider_error", code ? `${summary} (${code})` : summary);
}

function pcmToBase64(samples: Int16Array): string {
  const bytes = Buffer.allocUnsafe(samples.byteLength);
  for (let i = 0; i < samples.length; i++) bytes.writeInt16LE(samples[i], 2 * i);
  return bytes.toString("base64");
}

function decodePcm(delta: unknown): Int16Array {
  if (typeof delta !== "string" || !delta.length || delta.length % 4 || !/^[A-Za-z0-9+/]+={0,2}$/.test(delta)) {
    throw new OpenAiRealtimeError("protocol_error", "Invalid base64 audio delta");
  }
  const bytes = Buffer.from(delta, "base64");
  if (bytes.length % 2) throw new OpenAiRealtimeError("protocol_error", "Incomplete PCM16 sample");
  const samples = new Int16Array(bytes.length / 2);
  for (let i = 0; i < samples.length; i++) samples[i] = bytes.readInt16LE(2 * i);
  return samples;
}

function eventSize(event: RealtimeEvent): number {
  return 64 + (event.type === "audio" ? event.chunk.samples.byteLength : Buffer.byteLength(event.text));
}

function checkConfiguration(session: unknown) {
  if (!object(session) || (session.type !== undefined && session.type !== "realtime")) {
    throw new OpenAiRealtimeError("protocol_error", "Expected a Realtime session acknowledgement");
  }
  if (session.audio === undefined) return;
  if (!object(session.audio)) throw new OpenAiRealtimeError("protocol_error", "Invalid acknowledged audio configuration");
  for (const direction of ["input", "output"]) {
    const port = session.audio[direction];
    if (port === undefined) continue;
    if (!object(port)) throw new OpenAiRealtimeError("protocol_error", `Invalid acknowledged audio ${direction}`);
    const pcm = port.format;
    if (pcm !== undefined && (!object(pcm) || (pcm.type !== undefined && pcm.type !== format.type) ||
        (pcm.rate !== undefined && pcm.rate !== format.rate))) {
      throw new OpenAiRealtimeError("protocol_error", `Incompatible acknowledged audio ${direction} format`);
    }
    if (direction === "input" && port.turn_detection != null) {
      throw new OpenAiRealtimeError("protocol_error", "Realtime session retained automatic turn detection");
    }
  }
}

// Keep queued deltas in the reply, so interrupt can drop them even when a reader is paused.
class ReplyEvents implements AsyncIterable<RealtimeEvent> {
  #queue: RealtimeEvent[] = [];
  #bytes = 0;
  #end = false;
  #consumer = false;
  #failure?: { reason: unknown };
  #wake?: () => void;
  deliveredSamples = 0;

  push(event: RealtimeEvent) {
    if (this.#end) return;
    this.#bytes += eventSize(event);
    if (this.#bytes > maxQueueBytes) throw new OpenAiRealtimeError("protocol_error", "Realtime output exceeded its queue limit");
    this.#queue.push(event);
    this.#wake?.();
  }
  finish() {
    this.#end = true;
    this.#wake?.();
  }
  discard() {
    this.#queue = [];
    this.#bytes = 0;
    this.finish();
  }
  fail(reason: unknown) {
    this.#failure = { reason };
    this.discard();
  }
  async *[Symbol.asyncIterator](): AsyncGenerator<RealtimeEvent> {
    if (this.#consumer) throw new TypeError("A Realtime reply has one consumer");
    this.#consumer = true;
    try {
      while (true) {
        if (this.#failure) throw this.#failure.reason;
        const event = this.#queue.shift();
        if (event) {
          this.#bytes -= eventSize(event);
          if (event.type === "audio") this.deliveredSamples += event.chunk.samples.length;
          yield event;
        } else if (this.#end) {
          return;
        } else {
          await new Promise<void>(resolve => { this.#wake = resolve; });
          this.#wake = undefined;
        }
      }
    } finally {
      this.discard();
    }
  }
}

type ServerEvent = Record<string, unknown>;
type Send = (event: ServerEvent) => Promise<void>;

interface PendingInterruption {
  playedSamples: number;
  audioEndMs: number;
  sentHistoryEdit: boolean;
  historyConfirmed: boolean;
  result: PromiseWithResolvers<RealtimeInterruption>;
}

class ModelReply implements RealtimeReply {
  readonly id: string;
  readonly events = new ReplyEvents();
  status?: RealtimeInterruption["status"];
  #samples = 0;
  #itemId?: string;
  #contentIndex?: number;
  #interruption?: PendingInterruption;
  readonly #send: Send;
  readonly #isCurrent: () => boolean;

  constructor(id: string, send: Send, isCurrent: () => boolean) {
    this.id = id;
    this.#send = send;
    this.#isCurrent = isCurrent;
  }
  get busy() {
    return !this.status || Boolean(this.#interruption && !this.#interruption.historyConfirmed);
  }
  async interrupt(playedSamples: number): Promise<RealtimeInterruption> {
    if (!this.#isCurrent()) throw new TypeError("This response is no longer the current turn");
    if (!Number.isSafeInteger(playedSamples) || playedSamples < 0 || playedSamples > this.events.deliveredSamples) {
      throw new RangeError("Played samples must be within the delivered 24 kHz audio");
    }
    if (this.#interruption) {
      if (playedSamples !== this.#interruption.playedSamples) throw new RangeError("The interruption already has a playout position");
      return this.#interruption.result.promise;
    }
    const interruption = this.#interruption = {
      playedSamples, audioEndMs: Math.floor(playedSamples / 24),
      sentHistoryEdit: false, historyConfirmed: false, result: Promise.withResolvers<RealtimeInterruption>(),
    };
    this.events.discard();
    if (!this.status) {
      void this.#send({ type: "response.cancel", response_id: this.id, event_id: "cancel_" + this.id }).catch(() => {});
    }
    this.#adjustHistory();
    return interruption.result.promise;
  }
  #adjustHistory() {
    const pending = this.#interruption;
    if (!pending) return;
    if (this.#itemId && !pending.sentHistoryEdit && (pending.audioEndMs === 0 || this.#contentIndex !== undefined)) {
      pending.sentHistoryEdit = true;
      const edit = pending.audioEndMs === 0
        ? { type: "conversation.item.delete", item_id: this.#itemId }
        : { type: "conversation.item.truncate", item_id: this.#itemId, content_index: this.#contentIndex, audio_end_ms: pending.audioEndMs };
      void this.#send(edit).catch(() => {});
    }
    // A response cancelled before creating an assistant item has no history to edit.
    if (this.status && !this.#itemId) pending.historyConfirmed = true;
    if (this.status && pending.historyConfirmed) pending.result.resolve({ status: this.status, audioEndMs: pending.audioEndMs });
  }
  acknowledge(event: ServerEvent) {
    const pending = this.#interruption;
    if (!pending?.sentHistoryEdit || event.item_id !== this.#itemId) return;
    if (pending.audioEndMs === 0 ? event.type !== "conversation.item.deleted" :
        event.type !== "conversation.item.truncated" || event.content_index !== this.#contentIndex || event.audio_end_ms !== pending.audioEndMs) return;
    pending.historyConfirmed = true;
    this.#adjustHistory();
  }
  #rememberItem(id: unknown) {
    if (typeof id !== "string" || !id || (this.#itemId && this.#itemId !== id)) {
      throw new OpenAiRealtimeError("protocol_error", "Expected one assistant audio item per reply");
    }
    this.#itemId = id;
  }
  receive(event: ServerEvent) {
    switch (event.type) {
      case "response.output_item.added":
        if (object(event.item) && event.item.role === "assistant") this.#rememberItem(event.item.id);
        break;
      case "response.output_audio.delta": {
        if (this.status) return;
        this.#rememberItem(event.item_id);
        const index = event.content_index;
        if (typeof index !== "number" || !Number.isSafeInteger(index) || index < 0 ||
            (this.#contentIndex !== undefined && this.#contentIndex !== index)) {
          throw new OpenAiRealtimeError("protocol_error", "Unexpected audio content index");
        }
        this.#contentIndex = index;
        if (this.#interruption) break;
        const samples = decodePcm(event.delta);
        this.events.push({ type: "audio", chunk: { samples, startSample: this.#samples, sampleRateHz: 24000 } });
        this.#samples += samples.length;
        break;
      }
      case "response.output_audio_transcript.delta":
      case "response.output_text.delta":
        if (this.status) return;
        this.#rememberItem(event.item_id);
        if (this.#interruption) break;
        if (typeof event.delta !== "string") throw new OpenAiRealtimeError("protocol_error", "Malformed text delta");
        if (event.delta) this.events.push({ type: "text", text: event.delta });
        break;
      case "response.done": {
        if (this.status) return;
        const response = event.response;
        if (!object(response)) throw new OpenAiRealtimeError("protocol_error", "Malformed response completion");
        if (response.status !== "completed" && !(response.status === "cancelled" && this.#interruption)) {
          const details = response.status_details;
          throw providerFailure("OpenAI did not complete the response", object(details) ? details.error : undefined);
        }
        if (!this.#itemId && Array.isArray(response.output)) {
          const item = response.output.find(item => object(item) && item.role === "assistant");
          if (item) this.#rememberItem(item.id);
        }
        this.status = response.status as RealtimeInterruption["status"];
        this.events.finish();
        break;
      }
      default: return;
    }
    this.#adjustHistory();
  }
  fail(reason: unknown) {
    if (!this.status || this.busy) this.events.fail(reason);
    this.#interruption?.result.reject(reason);
  }
}

export function createOpenAiRealtimeProvider(options: OpenAiRealtimeOptions): RealtimeProvider & {
  openConversation(signal: AbortSignal): Promise<RealtimeConversation>;
} {
  const { apiKey, addonPath, instructions, model = "gpt-realtime-mini" } = options;
  if (typeof apiKey !== "string" || !/^[\x21-\x7e]+$/.test(apiKey)) throw new TypeError("Expected an OpenAI API key");
  if (!addonPath?.trim() || !model.trim()) throw new TypeError("Expected a speech addon path and model name");
  const endpoint = new URL(options.endpoint ?? "wss://api.openai.com/v1/realtime");
  const loopback = ["127.0.0.1", "[::1]", "localhost"].includes(endpoint.hostname);
  if (endpoint.username || endpoint.password || endpoint.hash ||
      (endpoint.origin !== "wss://api.openai.com" && !(loopback && ["ws:", "wss:"].includes(endpoint.protocol)))) {
    throw new TypeError("Expected the OpenAI WSS endpoint or a loopback WebSocket");
  }
  endpoint.searchParams.set("model", model);

  async function connect(signal: AbortSignal, singleTurn: boolean) {
    signal.throwIfAborted();
    let framer = createRealtimeInputFramer(addonPath);
    const socket = new WebSocket(endpoint, {
      headers: { Authorization: `Bearer ${apiKey}` }, followRedirects: false, perMessageDeflate: false,
      maxPayload: 2 * maxQueueBytes,
    });
    const ready = Promise.withResolvers<void>();
    const closed = Promise.withResolvers<void>();
    const ended = Promise.withResolvers<void>();
    // Also notify a single-turn caller stalled on its source before commit.
    void ended.promise.catch(() => {});
    let phase: "created" | "updated" | "input" | "closed" = "created";
    let failure: { reason: unknown } | undefined;
    let creating: PromiseWithResolvers<RealtimeReply> | undefined;
    let reply: ModelReply | undefined;
    const pendingCancelEvents = new Set<string>();
    let nextSample = 0;
    let writing = false;

    function end(reason?: { reason: unknown }) {
      if (phase === "closed") return;
      phase = "closed";
      failure = reason;
      abortListener[Symbol.dispose]();
      const why = reason ? reason.reason : new Error("Realtime conversation closed");
      ready.reject(why);
      creating?.reject(why);
      reply?.fail(why);
      if (reason) {
        ended.reject(why);
        socket.terminate();
      } else {
        ended.resolve();
        socket.close(1000);
      }
    }
    const abortListener = addAbortListener(signal, () => end({ reason: signal.reason }));
    const fail = (reason: unknown) => end({ reason });
    function ensureOpen() {
      if (failure) throw failure.reason;
      if (phase === "closed") throw new Error("Realtime conversation closed");
    }
    async function send(event: ServerEvent) {
      ensureOpen();
      if (event.type === "response.cancel" && typeof event.event_id === "string") pendingCancelEvents.add(event.event_id);
      try {
        await new Promise<void>((resolve, reject) => socket.send(JSON.stringify(event), error => {
          if (error) reject(new OpenAiRealtimeError("connection_failed", "Sending a Realtime event failed"));
          else resolve();
        }));
      } catch (error) {
        fail(error);
        throw error;
      }
    }
    function receive(event: unknown) {
      if (!object(event) || typeof event.type !== "string") throw new OpenAiRealtimeError("protocol_error", "Malformed Realtime event");
      switch (event.type) {
        case "session.created":
          if (phase !== "created") throw new OpenAiRealtimeError("protocol_error", "Unexpected session creation");
          phase = "updated";
          void send({ type: "session.update", session: {
            type: "realtime", instructions, output_modalities: ["audio"],
            audio: { input: { format, turn_detection: null }, output: { format } },
          } }).catch(fail);
          break;
        case "session.updated":
          if (phase !== "updated") throw new OpenAiRealtimeError("protocol_error", "Unexpected session update");
          checkConfiguration(event.session);
          phase = "input";
          ready.resolve();
          break;
        case "error": {
          const error = event.error;
          // The model can finish while a targeted cancel is on the wire. Its done
          // event still establishes the final status. All history edits must be acknowledged.
          if (object(error) && error.code === "response_cancel_not_active" &&
              typeof error.event_id === "string" && pendingCancelEvents.delete(error.event_id)) return;
          throw providerFailure("OpenAI reported a Realtime error", error);
        }
        case "response.created": {
          const response = event.response;
          if (!creating || !object(response) || typeof response.id !== "string" || !response.id) {
            throw new OpenAiRealtimeError("protocol_error", "Unexpected response creation");
          }
          const current: ModelReply = new ModelReply(response.id, send, () => reply === current && phase !== "closed");
          reply = current;
          creating.resolve(current);
          creating = undefined;
          break;
        }
        case "conversation.item.deleted":
        case "conversation.item.truncated":
          reply?.acknowledge(event);
          break;
        case "response.output_item.added":
        case "response.output_audio.delta":
        case "response.output_audio_transcript.delta":
        case "response.output_text.delta":
        case "response.done": {
          const id = event.type === "response.done" && object(event.response) ? event.response.id : event.response_id;
          if (typeof id !== "string" || !id) throw new OpenAiRealtimeError("protocol_error", "Missing response ID");
          if (!reply || id !== reply.id) return;
          reply.receive(event);
          if (event.type === "response.done" && reply.status === "cancelled") pendingCancelEvents.delete("cancel_" + reply.id);
          if (singleTurn && reply.status) end();
        }
      }
    }
    socket.on("message", (data, binary) => {
      if (phase === "closed") return;
      try {
        if (binary) throw new OpenAiRealtimeError("protocol_error", "Expected a JSON text event");
        receive(JSON.parse(data.toString()));
      } catch (cause) {
        fail(cause instanceof SyntaxError ? new OpenAiRealtimeError("protocol_error", "Invalid JSON event") : cause);
      }
    });
    socket.on("unexpected-response", (_request, response) => {
      response.destroy();
      fail(new OpenAiRealtimeError("connection_failed", `Realtime handshake returned HTTP ${response.statusCode}`));
    });
    socket.on("error", () => fail(new OpenAiRealtimeError("connection_failed", "Realtime WebSocket failed")));
    socket.on("close", code => {
      fail(new OpenAiRealtimeError("connection_failed", `Realtime WebSocket closed (${code}) before completion`));
      closed.resolve();
    });
    await ready.promise;

    function canWrite() {
      ensureOpen();
      if (writing || creating || reply?.busy) throw new TypeError("Finish the pending turn operation before submitting audio");
    }
    async function appendAudio(chunk: PcmChunk) {
      canWrite();
      if (!chunk || chunk.sampleRateHz !== 16000 || !isInt16Array(chunk.samples) || !chunk.samples.length ||
          chunk.startSample !== nextSample || !Number.isSafeInteger(nextSample + chunk.samples.length)) {
        throw new TypeError("Expected contiguous nonempty 16 kHz PCM16 chunks starting at sample zero");
      }
      if (reply) { framer = createRealtimeInputFramer(addonPath); reply = undefined; }
      writing = true;
      try {
        const count = chunk.samples.length;
        for (const block of framer.push(chunk.samples)) await send({ type: "input_audio_buffer.append", audio: pcmToBase64(block) });
        nextSample += count;
      } catch (cause) {
        fail(cause);
        throw cause;
      } finally {
        writing = false;
      }
    }
    async function commit() {
      canWrite();
      if (!nextSample) throw new TypeError("Expected audio before committing a Realtime turn");
      const result = creating = Promise.withResolvers<RealtimeReply>();
      nextSample = 0;
      async function requestReply() {
        for (const block of framer.flush()) await send({ type: "input_audio_buffer.append", audio: pcmToBase64(block) });
        await send({ type: "input_audio_buffer.commit" });
        await send({ type: "response.create" });
      }
      void requestReply().catch(fail);
      return result.promise;
    }
    return {
      appendAudio, commit, close: () => { end(); return closed.promise; },
      abort: (reason: unknown) => { fail(reason); return closed.promise; }, ended: ended.promise,
    };
  }

  return {
    openConversation: signal => connect(signal, false),
    async open(signal) {
      const session = await connect(signal, true);
      const committed = Promise.withResolvers<RealtimeReply>();
      void committed.promise.catch(() => {});
      const input = new WritableStream<PcmChunk>({
        start(controller) { void session.ended.catch(reason => { controller.error(reason); committed.reject(reason); }); },
        async write(chunk) {
          try { await session.appendAudio(chunk); }
          catch (cause) { void session.abort(cause); throw cause; }
        },
        async close() {
          try { committed.resolve(await session.commit()); }
          catch (cause) { committed.reject(cause); throw cause; }
        },
        abort: reason => session.abort(reason),
      });
      const output = new ReadableStream<RealtimeEvent>({
        start(controller) {
          async function forward() {
            for await (const event of (await committed.promise).events) {
              if (eventSize(event) > (controller.desiredSize ?? 0)) {
                throw new OpenAiRealtimeError("protocol_error", "Realtime output exceeded its queue limit");
              }
              controller.enqueue(event);
            }
            controller.close();
          }
          void forward().catch(reason => {
            controller.error(reason);
            void session.abort(reason);
          });
        },
        cancel: reason => session.abort(reason),
      }, { highWaterMark: maxQueueBytes, size: eventSize });
      return { input, output };
    },
  };
}
