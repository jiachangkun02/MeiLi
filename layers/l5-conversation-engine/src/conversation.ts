import { addAbortListener } from "node:events";
import { ReadableStream } from "node:stream/web";
import { isInt16Array } from "node:util/types";
import type { PcmChunk, RealtimeConversation, RealtimeReply, SynthesizedAudioChunk } from "@meili/model-interface";
import { createWebRtcVad, type VoiceActivityDetector } from "./vad.ts";

export interface ReplyPlayback {
  write(chunk: SynthesizedAudioChunk): Promise<void>;
  /** Finish playback, release the device, and allow stop() to interrupt the wait. */
  drain(): Promise<void>;
  /** Drop pending audio and return the number of this reply's 24 kHz samples already played. */
  stop(): number | Promise<number>;
}

export type VoiceEvent =
  | { type: "speech_start" | "speech_end" }
  | { type: "reply_started" | "reply_finished"; replyId: string }
  | { type: "text"; replyId: string; text: string }
  | { type: "interrupted"; replyId: string; playedSamples: number; audioEndMs: number; status: "completed" | "cancelled" };

export interface VoiceConversationOptions {
  openSession(signal: AbortSignal): Promise<RealtimeConversation>;
  microphone(signal: AbortSignal): AsyncIterable<PcmChunk>;
  createPlayback(replyId: string): ReplyPlayback;
  createVad?(): Promise<VoiceActivityDetector>;
  onEvent?(event: VoiceEvent): void;
}

// The capture loop can supersede a turn even while its commit is waiting for a reply ID.
class VoiceTurn {
  private readonly options: VoiceConversationOptions;
  private readonly fail: (cause: unknown) => void;
  private reply?: RealtimeReply;
  private playback?: ReplyPlayback;
  private stopped?: Promise<number>;
  private muted = false;
  private finished = false;
  repair?: Promise<void>;
  playing?: Promise<void>;
  inputSamples = 0;

  constructor(options: VoiceConversationOptions, fail: (cause: unknown) => void) {
    this.options = options;
    this.fail = fail;
  }

  start(reply: RealtimeReply) {
    this.reply = reply;
    if (this.muted) {
      this.repairHistory(reply);
      return;
    }
    this.playback = this.options.createPlayback(reply.id);
    this.options.onEvent?.({ type: "reply_started", replyId: reply.id });
    this.playing = this.play(reply, this.playback);
    void this.playing.catch(this.fail);
  }

  private async play(reply: RealtimeReply, playback: ReplyPlayback) {
    try {
      for await (const event of reply.events) {
        if (this.muted) return;
        if (event.type === "audio") await playback.write(event.chunk);
        else this.options.onEvent?.({ type: "text", replyId: reply.id, text: event.text });
      }
      if (this.muted) return;
      await playback.drain();
    } catch (cause) {
      if (this.muted) return; // A stopped device can reject a pending write or drain.
      throw cause;
    }
    if (!this.muted) {
      this.finished = true;
      this.options.onEvent?.({ type: "reply_finished", replyId: reply.id });
    }
  }

  private async stopPlayback(): Promise<number> {
    return this.playback ? this.playback.stop() : 0;
  }

  stop(): Promise<number> {
    this.muted = true;
    return this.stopped ??= this.stopPlayback();
  }

  private repairHistory(reply: RealtimeReply) {
    this.repair = (async () => {
      const playedSamples = await this.stop();
      const { status, audioEndMs } = await reply.interrupt(playedSamples);
      this.options.onEvent?.({ type: "interrupted", replyId: reply.id, playedSamples, status, audioEndMs });
    })();
    void this.repair.catch(this.fail);
  }

  supersede() {
    if (this.finished || this.muted) return;
    this.muted = true;
    if (this.reply) this.repairHistory(this.reply);
  }

  async dispose() {
    if (!this.finished) await this.stop();
  }
}

const frameSize = 320;
const startFrames = 5;
const endFrames = 15;
const preRollFrames = 10;
const maxPendingSamples = 5 * 16_000;

/** Own the microphone, VAD, model session and per-reply playback for this call. */
export async function runVoiceConversation(options: VoiceConversationOptions, signal: AbortSignal): Promise<void> {
  signal.throwIfAborted();
  const stop = new AbortController();
  const active = AbortSignal.any([signal, stop.signal]);
  let failure: { reason: unknown } | undefined;
  const fail = (cause: unknown) => {
    if (active.aborted) return;
    failure = { reason: cause };
    stop.abort(cause);
  };
  const vad = await (options.createVad?.() ?? createWebRtcVad());
  let session: RealtimeConversation | undefined;
  let reader: ReturnType<ReadableStream<PcmChunk>["getReader"]> | undefined;
  let lastTurn: VoiceTurn | undefined;
  let closing: Promise<void> | undefined;
  function release() {
    return closing ??= Promise.allSettled([
      Promise.resolve().then(() => reader?.cancel(active.reason)),
      Promise.resolve().then(() => lastTurn?.dispose()),
      Promise.resolve().then(() => session?.close()),
    ]).then(results => {
      for (const result of results) if (result.status === "rejected") throw result.reason;
    });
  }
  const cancelled = Promise.withResolvers<never>();
  void cancelled.promise.catch(() => {});
  let listener: Disposable | undefined;
  try {
    active.throwIfAborted();
    const model = session = await options.openSession(active);
    active.throwIfAborted();
    reader = ReadableStream.from(options.microphone(active)).getReader();
    listener = addAbortListener(active, () => {
      cancelled.reject(active.reason);
      void release().catch(() => {});
    });
    let pending = Promise.resolve();
    let queuedSamples = 0;
    // Keep capturing while a write, response creation or history acknowledgement is in flight.
    function schedule(task: () => Promise<void>, samples = 0) {
      queuedSamples += samples;
      if (queuedSamples > maxPendingSamples) throw new RangeError("Voice input pending for more than five seconds of audio");
      pending = pending.then(async () => {
        active.throwIfAborted();
        try { await task(); } finally { queuedSamples -= samples; }
      });
      void pending.catch(fail);
    }
    function append(turn: VoiceTurn, samples: Int16Array) {
      const chunk: PcmChunk = { sampleRateHz: 16000, startSample: turn.inputSamples, samples };
      turn.inputSamples += samples.length;
      schedule(() => model.appendAudio(chunk), samples.length);
    }

    let talking = false;
    let consecutive = 0;
    let nextSample = 0;
    let shortTail = false;
    const preRoll: Int16Array[] = [];
    function endTurn(turn: VoiceTurn) {
      talking = false;
      consecutive = 0;
      options.onEvent?.({ type: "speech_end" });
      schedule(async () => {
        const reply = await model.commit();
        active.throwIfAborted();
        turn.start(reply);
      });
    }
    while (true) {
      const item = await reader.read();
      active.throwIfAborted();
      if (item.done) break;
      const frame = item.value;
      if (shortTail || frame?.sampleRateHz !== 16000 || frame.startSample !== nextSample ||
          !isInt16Array(frame.samples) || !frame.samples.length || frame.samples.length > frameSize) {
        throw new TypeError("Expected consecutive mono 16 kHz PCM16 frames of 320 samples with an optional short final frame");
      }
      const samples = new Int16Array(frame.samples);
      nextSample += samples.length;
      shortTail = samples.length < frameSize;
      const analysis = shortTail ? new Int16Array(frameSize) : samples;
      if (shortTail) analysis.set(samples);
      const speech = vad.isSpeech(analysis);
      if (talking) {
        append(lastTurn!, samples);
        consecutive = speech ? 0 : consecutive + 1;
        if (consecutive === endFrames) endTurn(lastTurn!);
      } else {
        preRoll.push(samples);
        if (preRoll.length > preRollFrames) preRoll.shift();
        consecutive = speech ? consecutive + 1 : 0;
        if (consecutive < startFrames) continue;
        const prior = lastTurn;
        prior?.supersede();
        if (prior) schedule(async () => { await prior.repair; });
        lastTurn = new VoiceTurn(options, fail);
        talking = true;
        consecutive = 0;
        options.onEvent?.({ type: "speech_start" });
        for (const prefix of preRoll) append(lastTurn, prefix);
        preRoll.length = 0;
      }
    }
    if (talking) endTurn(lastTurn!);
    await Promise.race([pending, cancelled.promise]);
    await Promise.race([lastTurn?.playing, cancelled.promise]);
    active.throwIfAborted();
  } catch (cause) {
    fail(cause);
    failure ??= { reason: active.reason };
  } finally {
    listener?.[Symbol.dispose]();
    try { await release(); } catch (cause) { failure ??= { reason: cause }; }
    try { reader?.releaseLock(); } catch (cause) { failure ??= { reason: cause }; }
    try { vad.close(); } catch (cause) { failure ??= { reason: cause }; }
  }
  if (failure) throw failure.reason;
  signal.throwIfAborted();
}
