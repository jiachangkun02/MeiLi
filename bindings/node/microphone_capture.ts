import { addAbortListener } from "node:events";
import { createRequire } from "node:module";
import { resolve } from "node:path";

const require = createRequire(import.meta.url);
const { CaptureRequest, OpenCapture, CloseCapture } = require("./generated/capture_control_pb.js");

export interface MicrophoneOptions {
  /** ALSA capture PCM. Defaults to the system default input. */
  device?: string;
  /** Maximum number of captured 20 ms frames waiting for the reader. Default 8. */
  capacityFrames?: number;
}

interface Frame {
  samples: Int16Array;
  sampleRateHz: 16000;
  startSample: number;
}

interface CaptureHandle {
  releaseFrame(): void;
  close(request: Uint8Array): Promise<void>;
}

interface CaptureBinding {
  startSpeechCapture?(request: Uint8Array, onFrame: (error: Error | null, samples: Int16Array | null) => void): CaptureHandle;
}

function openRequest(device: string, capacity: number): Uint8Array {
  const open = new OpenCapture();
  open.setDevice(device);
  open.setCapacityFrames(capacity);
  const request = new CaptureRequest();
  request.setOpen(open);
  return request.serializeBinary();
}

function closeRequest(): Uint8Array {
  const request = new CaptureRequest();
  request.setClose(new CloseCapture());
  return request.serializeBinary();
}

const closeBytes = closeRequest();
type Read = IteratorResult<Frame, void>;
const done = (): Read => ({ done: true, value: undefined });

// Node retains the frame callback until close. Keep its state separate from
// the public iterator so an abandoned iterator can release the device.
class CaptureSession {
  private handle?: CaptureHandle;
  private buffered: Int16Array[] = [];
  private pending?: ReturnType<typeof Promise.withResolvers<Read>>;
  private stopped = false;
  private failure?: { reason: unknown };
  private closed: Promise<void> = Promise.resolve();
  private abortListener?: ReturnType<typeof addAbortListener>;
  private startSample = 0;
  private readonly addonPath: string;
  private readonly device: string;
  private readonly capacity: number;
  private readonly signal: AbortSignal;

  constructor(addonPath: string, options: MicrophoneOptions, signal: AbortSignal) {
    this.addonPath = addonPath;
    this.device = options.device ?? "default";
    this.capacity = options.capacityFrames ?? 8;
    this.signal = signal;
  }

  private open() {
    this.signal.throwIfAborted();
    if (typeof this.device !== "string" || !this.device || this.device.includes("\0"))
      throw new TypeError("Expected a nonempty ALSA device name without NUL");
    if (!Number.isInteger(this.capacity) || this.capacity < 1 || this.capacity > 1024)
      throw new RangeError("capacityFrames must be an integer from 1 to 1024");
    const binding: CaptureBinding = require(resolve(this.addonPath));
    if (!binding.startSpeechCapture)
      throw Object.assign(new Error("Build the speech addon with ALSA capture enabled"), { code: "unsupported_format" });
    this.handle = binding.startSpeechCapture(openRequest(this.device, this.capacity), (error, samples) => {
      if (this.stopped) return;
      if (error) { this.stop({ reason: error }); return; }
      if (!samples) { this.stop(); return; }
      if (this.pending) {
        const read = this.pending;
        this.pending = undefined;
        read.resolve(this.deliver(samples));
      } else {
        this.buffered.push(samples);
      }
    });
    this.abortListener = addAbortListener(this.signal, () => { void this.stop({ reason: this.signal.reason }); });
  }

  private deliver(samples: Int16Array): Read {
    const value: Frame = { samples, startSample: this.startSample, sampleRateHz: 16000 };
    this.startSample += samples.length;
    this.handle!.releaseFrame();
    return { done: false, value };
  }

  private async terminalRead(): Promise<Read> {
    const failure = this.failure;
    this.failure = undefined;
    await this.closed;
    if (failure) throw failure.reason;
    return done();
  }

  async read(): Promise<Read> {
    if (!this.stopped && !this.handle) {
      try { this.open(); } catch (reason) { this.stop({ reason }); }
    }
    if (this.stopped) return this.terminalRead();
    const samples = this.buffered.shift();
    if (samples) return this.deliver(samples);
    if (this.pending)
      throw Object.assign(new Error("Only one microphone read may be pending"), { code: "invalid_state" });
    this.pending = Promise.withResolvers<Read>();
    return this.pending.promise;
  }

  stop(failure?: { reason: unknown }): Promise<void> {
    if (this.stopped) {
      if (!failure) this.failure = undefined; // Explicit return discards an unread terminal error.
      return this.closed;
    }
    this.stopped = true;
    this.abortListener?.[Symbol.dispose]();
    this.abortListener = undefined;
    this.buffered = [];
    this.failure = failure;
    this.closed = this.handle?.close(closeBytes) ?? this.closed;
    this.handle = undefined;
    if (this.pending) {
      const read = this.pending;
      this.pending = undefined;
      read.resolve(this.terminalRead());
    }
    return this.closed;
  }
}

const cleanup = new FinalizationRegistry<CaptureSession>(session => { void session.stop(); });

/** Opens on the first pull. Return the iterator or abort the signal to release the device. */
export function captureMicrophone(addonPath: string, options: MicrophoneOptions, signal: AbortSignal) {
  const session = new CaptureSession(addonPath, options, signal);
  const iterator = {
    [Symbol.asyncIterator]() { return this; },
    async next(): Promise<Read> {
      // A pending read owns the device until it settles, even when the caller
      // only keeps the Promise returned by captureMicrophone(...).next().
      const result = await session.read();
      if (result.done) cleanup.unregister(this);
      return result;
    },
    async return(): Promise<Read> {
      await session.stop();
      cleanup.unregister(this);
      return done();
    },
  };
  cleanup.register(iterator, session, iterator);
  return iterator;
}
