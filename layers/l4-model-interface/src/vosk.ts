import { isInt16Array } from "node:util/types";
import { AsrError, type AsrProvider, type PcmChunk, type TranscriptEvent } from "./asr.ts";

// The reference server matches the EOF command as a literal string.
const EOF = '{"eof" : 1}';
const samplesPerPacket = 3200;

function littleEndianPcm(samples: Int16Array): Uint8Array<ArrayBuffer> {
  const bytes = new Uint8Array(samples.length * 2);
  const view = new DataView(bytes.buffer);
  for (let i = 0; i < samples.length; i++) view.setInt16(i * 2, samples[i], true);
  return bytes;
}

function parseReply(data: unknown): TranscriptEvent {
  if (typeof data !== "string") throw new AsrError("protocol_error", "Expected a Vosk JSON text message");
  let record;
  try {
    record = JSON.parse(data);
  } catch (cause) {
    throw new AsrError("protocol_error", "Invalid Vosk JSON", { cause });
  }
  if (record && typeof record === "object") {
    if (typeof record.partial === "string" && !("text" in record)) return { type: "partial", text: record.partial };
    if (typeof record.text === "string" && !("partial" in record)) return { type: "final", text: record.text };
  }
  throw new AsrError("protocol_error", "Expected a Vosk partial or text result");
}

// Each completed operation detaches its abort listener, even on a stream lasting hours.
function interruptible<T>(task: Promise<T>, signal: AbortSignal): Promise<T> {
  return new Promise<T>((resolve, reject) => {
    const abort = () => reject(signal.reason);
    task.then(
      (value) => { signal.removeEventListener("abort", abort); resolve(value); },
      (error) => { signal.removeEventListener("abort", abort); reject(error); },
    );
    if (signal.aborted) abort();
    else signal.addEventListener("abort", abort, { once: true });
  });
}

export class VoskAsrProvider implements AsrProvider {
  readonly #url: string;

  constructor(url: string) {
    const endpoint = new URL(url);
    if (endpoint.protocol !== "ws:" && endpoint.protocol !== "wss:") throw new TypeError("Expected a ws or wss URL");
    this.#url = endpoint.href;
  }

  async *transcribe(audio: AsyncIterable<PcmChunk>, signal: AbortSignal): AsyncGenerator<TranscriptEvent> {
    signal.throwIfAborted();
    const socket = new WebSocket(this.#url);
    const failure = new AbortController();
    const stopped = AbortSignal.any([signal, failure.signal]);
    let reader: AsyncIterator<PcmChunk> | undefined;
    let receive: ((value: unknown) => void) | undefined;

    function releaseInput() {
      const input = reader;
      reader = undefined;
      return input?.return?.();
    }

    function stop() {
      socket.close();
      // A source can be parked indefinitely inside next(). Request cleanup without
      // waiting for it to finish before reporting cancellation or transport failure.
      void Promise.resolve().then(releaseInput).catch(() => {});
    }
    stopped.addEventListener("abort", stop, { once: true });

    socket.onerror = () => failure.abort(new AsrError("connection_failed", "Vosk WebSocket connection failed"));
    socket.onclose = (event) => failure.abort(new AsrError("connection_failed", `Vosk WebSocket closed (${event.code}) before completion`));
    socket.onmessage = (event) => {
      const accept = receive;
      receive = undefined;
      if (accept) accept(event.data);
      else failure.abort(new AsrError("protocol_error", "Unexpected Vosk message without a request"));
    };

    async function exchange(data: Uint8Array<ArrayBuffer> | string) {
      stopped.throwIfAborted();
      const reply = new Promise<unknown>((resolve) => { receive = resolve; });
      socket.send(data);
      return parseReply(await interruptible(reply, stopped));
    }

    try {
      await interruptible(new Promise<void>((resolve) => { socket.onopen = () => resolve(); }), stopped);
      stopped.throwIfAborted();
      socket.send(JSON.stringify({ config: { sample_rate: 16000, words: false, max_alternatives: 0 } }));
      const source = audio[Symbol.asyncIterator]();
      reader = source;
      let expectedStart = 0;
      while (true) {
        stopped.throwIfAborted();
        const item = await interruptible(source.next(), stopped);
        if (item.done) { reader = undefined; break; }
        const chunk = item.value;
        if (!chunk || !isInt16Array(chunk.samples) || !chunk.samples.length || chunk.sampleRateHz !== 16000) {
          throw new AsrError("invalid_audio", "Vosk expects nonempty, mono 16 kHz signed PCM16 chunks");
        }
        const { samples } = chunk;
        if (chunk.startSample !== expectedStart || !Number.isSafeInteger(expectedStart + samples.length)) {
          throw new AsrError("invalid_audio", "Vosk expects contiguous sample offsets starting at zero");
        }
        expectedStart += samples.length;
        for (let offset = 0; offset < samples.length; offset += samplesPerPacket) {
          const event = await exchange(littleEndianPcm(samples.subarray(offset, offset + samplesPerPacket)));
          if (event.text.trim()) yield event;
        }
      }
      const tail = await exchange(EOF);
      if (tail.type !== "final") throw new AsrError("protocol_error", "Vosk EOF requires a final result");
      socket.close();
      if (tail.text.trim()) yield tail;
    } catch (cause) {
      // Preserve the first failure even when input.return() itself rejects or blocks.
      failure.abort(cause);
      throw cause;
    } finally {
      stopped.removeEventListener("abort", stop);
      socket.onmessage = null;
      socket.onclose = null;
      socket.onerror = null;
      socket.onopen = null;
      socket.close();
      if (!stopped.aborted) await releaseInput();
    }
  }
}
