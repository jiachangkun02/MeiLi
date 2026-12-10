import { createRequire } from "node:module";
import { resolve } from "node:path";
import { isArrayBuffer, isInt16Array } from "node:util/types";

interface NativeFramer {
  push(input: Int16Array): Int16Array[];
  flush(): Int16Array[];
}
interface SpeechBinding {
  SpeechFramer: new () => NativeFramer;
  PlaybackFramer: new (inputRateHz: number) => NativeFramer;
  RealtimeInputFramer: new () => NativeFramer;
}
interface PcmBlock {
  readonly sampleRateHz: number;
  readonly samples: Int16Array;
  readonly startSample: number;
}

const require = createRequire(import.meta.url);
function loadBinding(path: string): SpeechBinding {
  return require(resolve(path));
}

function outputChunks<Rate extends number>(sampleRateHz: Rate, signal: AbortSignal) {
  let startSample = 0;
  return function* (frames: Iterable<Int16Array>) {
    for (const samples of frames) {
      signal.throwIfAborted();
      const chunk = { samples, startSample, sampleRateHz };
      startSample += samples.length;
      yield chunk;
      signal.throwIfAborted();
    }
  };
}

function* pushSamples(framer: NativeFramer, input: Int16Array, limit: number) {
  const length = input.length;
  if (length <= limit) {
    yield* framer.push(input);
    return;
  }
  for (let offset = 0; offset < length; offset += limit) {
    yield* framer.push(input.subarray(offset, offset + limit));
  }
}

/** Stream mono 16 kHz PCM16 to 24 kHz. Consume each push before issuing the next one or flushing. */
export function createRealtimeInputFramer(addonPath: string) {
  const { RealtimeInputFramer } = loadBinding(addonPath);
  const framer = new RealtimeInputFramer();
  return {
    push(input: Int16Array) { return pushSamples(framer, input, 16_000); },
    flush() { return framer.flush(); },
  };
}

/**
 * Read mono PCM16 at 48 kHz. Each yielded chunk owns its 16 kHz samples.
 * A live source must observe the same signal to interrupt a pending read.
 */
export async function* frameSpeechAudio(
  addonPath: string,
  source: AsyncIterable<Int16Array>,
  signal: AbortSignal,
) {
  signal.throwIfAborted();
  const framer = new (loadBinding(addonPath).SpeechFramer)();
  const chunks = outputChunks(16000, signal);
  for await (const input of source) {
    signal.throwIfAborted();
    if (!isInt16Array(input)) throw new TypeError("Expected mono PCM16 in an Int16Array");
    yield* chunks(pushSamples(framer, input, 960));
  }
  signal.throwIfAborted();
  yield* chunks(framer.flush());
}

/**
 * Reframe a single model's mono PCM16 stream for playback at 48 kHz.
 * Input remains borrowed until the next input pull. Emitted samples are owned.
 * The caller and any blocking source should share the same cancellation signal.
 */
export async function* framePlaybackAudio(addonPath: string, source: AsyncIterable<PcmBlock>, signal: AbortSignal) {
  signal.throwIfAborted();
  const { PlaybackFramer } = loadBinding(addonPath);
  const chunks = outputChunks(48000, signal);
  let framer: NativeFramer | undefined;
  let inputRate = 0;
  let nextSample = 0;
  for await (const block of source) {
    signal.throwIfAborted();
    if (!block || !isInt16Array(block.samples)) throw new TypeError("Expected mono PCM16 in an Int16Array");
    const { samples, sampleRateHz, startSample } = block;
    if (!isArrayBuffer(samples.buffer) || samples.buffer.detached) {
      throw new TypeError("Playback requires an attached, unshared ArrayBuffer");
    }
    if (samples.length === 0) throw new RangeError("Playback audio requires nonempty PCM chunks");
    if (startSample !== nextSample) throw new RangeError("Playback sample offsets must be continuous from zero");
    if (!framer) {
      framer = new PlaybackFramer(sampleRateHz);
      inputRate = sampleRateHz;
    } else if (inputRate !== sampleRateHz) {
      throw new RangeError("Playback sample rate changed during the stream");
    }
    nextSample += samples.length;
    yield* chunks(pushSamples(framer, samples, inputRate));
  }
  signal.throwIfAborted();
  if (framer) yield* chunks(framer.flush());
}
