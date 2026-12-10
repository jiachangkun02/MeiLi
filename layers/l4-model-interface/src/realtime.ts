import { addAbortListener } from "node:events";
import { ReadableStream, type ReadableStreamDefaultReader, type WritableStream, type WritableStreamDefaultWriter } from "node:stream/web";
import { isInt16Array } from "node:util/types";
import type { PcmChunk } from "./asr.ts";
import type { SynthesizedAudioChunk } from "./tts.ts";

export type RealtimeEvent =
  | { readonly type: "text"; readonly text: string }
  | { readonly type: "audio"; readonly chunk: SynthesizedAudioChunk };

export interface RealtimeConnection {
  readonly input: WritableStream<PcmChunk>;
  readonly output: ReadableStream<RealtimeEvent>;
}

export interface RealtimeProvider {
  /** Return fresh, unlocked streams per call. The signal also governs the handshake. */
  open(signal: AbortSignal): Promise<RealtimeConnection>;
}

export interface RealtimeInterruption {
  /** Terminal generation status acknowledged by the provider. */
  readonly status: "cancelled" | "completed";
  /** End of the retained audio prefix on the provider's conversation clock. */
  readonly audioEndMs: number;
}

export interface RealtimeReply {
  readonly id: string;
  readonly events: AsyncIterable<RealtimeEvent>;
  /** Stop delivery, then reconcile provider history with actual playout for this reply. */
  interrupt(playedSamples: number): Promise<RealtimeInterruption>;
}

export interface RealtimeConversation {
  /** Append mono 16 kHz PCM. Sample offsets restart at zero for each user turn. */
  appendAudio(chunk: PcmChunk): Promise<void>;
  /** Finish this user turn and wait for its response to be created. */
  commit(): Promise<RealtimeReply>;
  close(): Promise<void>;
}

async function connect(provider: RealtimeProvider, signal: AbortSignal): Promise<RealtimeConnection> {
  const cancelled = Promise.withResolvers<never>();
  const listener = addAbortListener(signal, () => cancelled.reject(signal.reason));
  try {
    const opening = Promise.resolve().then(() => {
      signal.throwIfAborted();
      return provider.open(signal);
    }).then(connection => {
      // A handshake may still deliver its endpoints after the caller has left.
      if (signal.aborted) {
        void connection.input.abort(signal.reason).catch(() => {});
        void connection.output.cancel(signal.reason).catch(() => {});
        signal.throwIfAborted();
      }
      return connection;
    });
    return await Promise.race([opening, cancelled.promise]);
  } finally {
    listener[Symbol.dispose]();
  }
}

async function sendAudio(
  source: ReadableStreamDefaultReader<PcmChunk>, writer: WritableStreamDefaultWriter<PcmChunk>, signal: AbortSignal,
): Promise<void> {
  let startSample = 0;
  while (true) {
    signal.throwIfAborted();
    const frame = await source.read();
    signal.throwIfAborted();
    if (frame.done) {
      await writer.close();
      return;
    }
    const chunk = frame.value;
    if (!chunk || chunk.sampleRateHz !== 16000 || !isInt16Array(chunk.samples) || !chunk.samples.length
        || chunk.startSample !== startSample || !Number.isSafeInteger(startSample + chunk.samples.length)) {
      throw new TypeError("Expected contiguous nonempty 16 kHz PCM16 chunks starting at sample zero");
    }
    startSample += chunk.samples.length;
    await writer.write(chunk);
  }
}

/** Run one duplex exchange. Input EOF half-closes the connection and lets replies drain. */
export async function* streamRealtime(
  provider: RealtimeProvider,
  audio: (signal: AbortSignal) => AsyncIterable<PcmChunk>,
  signal: AbortSignal,
): AsyncGenerator<RealtimeEvent, void, void> {
  signal.throwIfAborted();
  const stop = new AbortController();
  const active = AbortSignal.any([signal, stop.signal]);
  let failure: { reason: unknown } | undefined;
  function fail(reason: unknown) {
    if (active.aborted) return;
    // AbortController supplies its own AbortError for undefined rejections.
    failure = { reason };
    stop.abort(reason);
  }
  let reader: ReadableStreamDefaultReader<RealtimeEvent> | undefined;
  let writer: WritableStreamDefaultWriter<PcmChunk> | undefined;
  let source: ReadableStreamDefaultReader<PcmChunk> | undefined;
  let listener: Disposable | undefined;
  let released = false;
  let outputEnded = false;
  function release() {
    if (released) return;
    released = true;
    void reader?.cancel(active.reason).catch(() => {});
    void writer?.abort(active.reason).catch(() => {});
    void source?.cancel(active.reason).catch(() => {});
    reader?.releaseLock();
    writer?.releaseLock();
    source?.releaseLock();
  }

  try {
    const connection = await connect(provider, active);
    writer = connection.input.getWriter();
    reader = connection.output.getReader();
    active.throwIfAborted();
    source = ReadableStream.from(audio(active)).getReader();
    listener = addAbortListener(active, release);
    // Either direction can fail while the other is idle or the consumer is paused.
    void reader.closed.then(() => {
      if (!active.aborted) {
        outputEnded = true;
        stop.abort();
      }
    }, fail);
    void writer.closed.catch(fail);
    void sendAudio(source, writer, active).catch(fail);
    while (true) {
      if (outputEnded) return;
      active.throwIfAborted();
      const item = await reader.read();
      // A final buffered event can satisfy read() in the same turn as closed.
      if (!outputEnded) active.throwIfAborted();
      if (item.done) return;
      yield item.value;
    }
  } catch (cause) {
    fail(cause);
    if (failure) throw failure.reason;
    signal.throwIfAborted();
    throw cause;
  } finally {
    stop.abort();
    release();
    listener?.[Symbol.dispose]();
  }
}
