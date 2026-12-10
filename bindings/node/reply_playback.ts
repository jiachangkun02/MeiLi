import { createRequire } from "node:module";
import { resolve } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { isInt16Array } from "node:util/types";

interface PcmChunk {
  readonly samples: Int16Array;
  readonly startSample: number;
  readonly sampleRateHz: number;
}
interface Device {
  tryWrite(samples: Int16Array): number;
  tryFinish(): boolean;
  stop(): number;
}
interface Framer {
  push(samples: Int16Array): Int16Array[];
  flush(): Int16Array[];
}
const require = createRequire(import.meta.url);

/** One 24 kHz mono response. Opening the ALSA PCM is deferred until the first write. */
export function openAlsaReplyPlayback(addonPath: string, deviceName = "default") {
  const interrupted = new AbortController();
  let device: Device | undefined;
  let framer: Framer | undefined;
  let nextSample = 0;
  let played: number | undefined;
  let failure: { reason: unknown } | undefined;
  let busy = false;

  function stop(): number {
    if (failure) throw failure.reason;
    if (played !== undefined) return played;
    try {
      // ALSA reports position on its 48 kHz device clock; count complete model samples.
      played = device ? Math.min(nextSample, Math.floor(device.stop() / 2)) : 0;
      return played;
    } catch (reason) {
      failure = { reason };
      throw reason;
    } finally {
      interrupted.abort();
      device = undefined;
      framer = undefined;
    }
  }

  function fail(reason: unknown): never {
    try { stop(); } catch { /* Preserve the original transfer error. */ }
    failure = { reason };
    throw reason;
  }

  async function waitForDevice() {
    try { await delay(2, undefined, { signal: interrupted.signal }); }
    catch (error) { if (!interrupted.signal.aborted) throw error; }
  }

  async function submit(frames: Int16Array[]) {
    for (const frame of frames) {
      let offset = 0;
      while (offset < frame.length && device) {
        const written = device.tryWrite(frame.subarray(offset));
        if (written === 0) await waitForDevice();
        else offset += written;
      }
      if (!device) return;
    }
  }

  return {
    async write(chunk: PcmChunk): Promise<void> {
      if (failure) throw failure.reason;
      if (busy || played !== undefined) throw new Error("Playback is busy or closed");
      if (chunk.sampleRateHz !== 24000 || !isInt16Array(chunk.samples) || !chunk.samples.length ||
          chunk.startSample !== nextSample || !Number.isSafeInteger(nextSample + chunk.samples.length)) {
        throw new TypeError("Expected contiguous mono 24 kHz PCM16 starting at sample zero");
      }
      busy = true;
      try {
        if (!device) {
          const native = require(resolve(addonPath)) as {
            PlaybackFramer: new (rate: number) => Framer;
            AlsaReplyPlayback?: new (name: string) => Device;
          };
          if (!native.AlsaReplyPlayback) throw new Error("The speech binding requires the ALSA playback backend");
          framer = new native.PlaybackFramer(24000);
          device = new native.AlsaReplyPlayback(deviceName);
        }
        nextSample += chunk.samples.length;
        for (let i = 0; i < chunk.samples.length && device; i += 24000) {
          await submit(framer!.push(chunk.samples.subarray(i, i + 24000)));
        }
      } catch (error) {
        fail(error);
      } finally {
        busy = false;
      }
    },
    async drain(): Promise<void> {
      if (failure) throw failure.reason;
      if (played !== undefined) return;
      if (busy) throw new Error("Wait for the pending playback operation before draining");
      busy = true;
      try {
        if (framer) await submit(framer.flush());
        while (device && !device.tryFinish()) await waitForDevice();
        if (played === undefined) played = nextSample;
        device = undefined;
        framer = undefined;
      } catch (error) {
        fail(error);
      } finally {
        busy = false;
      }
    },
    stop,
  };
}
