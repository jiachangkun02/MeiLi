import { isInt16Array } from "node:util/types";

/** One detector per consecutive mono 16 kHz microphone stream. */
export interface VoiceActivityDetector {
  /** Classify exactly 20 ms (320 signed PCM16 samples). The samples remain caller-owned. */
  isSpeech(samples: Int16Array): boolean;
  close(): void;
}

interface FvadModule {
  HEAP16: Int16Array;
  _fvad_new(): number;
  _fvad_free(handle: number): void;
  _fvad_set_mode(handle: number, mode: number): number;
  _fvad_set_sample_rate(handle: number, rate: number): number;
  _fvad_process(handle: number, pcm: number, samples: number): number;
  _malloc(bytes: number): number;
  _free(pointer: number): void;
}

async function loadFvad(): Promise<FvadModule> {
  // The Emscripten package exports a default factory without TS declarations.
  const { default: initialize } = await import(import.meta.resolve("@echogarden/fvad-wasm"));
  return initialize();
}

let runtime: Promise<FvadModule> | undefined;
const frameSamples = 320;

/** A higher mode rejects more background sound and can also miss quiet speech. */
export async function createWebRtcVad(mode: 0 | 1 | 2 | 3 = 2): Promise<VoiceActivityDetector> {
  if (!Number.isInteger(mode) || mode < 0 || mode > 3) throw new RangeError("Expected a WebRTC VAD mode from 0 to 3");
  const wasm = await (runtime ??= loadFvad());
  const handle = wasm._fvad_new();
  if (!handle) throw new Error("Failed to allocate WebRTC VAD");
  let pcm = 0;
  try {
    if (wasm._fvad_set_mode(handle, mode) !== 0 || wasm._fvad_set_sample_rate(handle, 16000) !== 0) {
      throw new Error("Failed to configure WebRTC VAD");
    }
    pcm = wasm._malloc(frameSamples * Int16Array.BYTES_PER_ELEMENT);
    if (!pcm) throw new Error("Failed to allocate WebRTC VAD input");
  } catch (error) {
    wasm._fvad_free(handle);
    throw error;
  }

  return {
    isSpeech(samples) {
      if (!pcm) throw new Error("WebRTC VAD is closed");
      if (!isInt16Array(samples)) throw new TypeError("Expected PCM16 in an Int16Array");
      if (samples.length !== frameSamples) throw new RangeError("Expected 320 mono samples at 16 kHz");
      wasm.HEAP16.set(samples, pcm / Int16Array.BYTES_PER_ELEMENT);
      const decision = wasm._fvad_process(handle, pcm, frameSamples);
      if (decision !== 0 && decision !== 1) throw new Error("WebRTC VAD failed to classify the frame");
      return decision === 1;
    },
    close() {
      if (!pcm) return;
      wasm._free(pcm);
      wasm._fvad_free(handle);
      pcm = 0;
    },
  };
}
