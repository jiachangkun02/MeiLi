/** Contiguous mono PCM16 with owned sample storage and a stream-relative sample clock. */
export interface SynthesizedAudioChunk {
  readonly samples: Int16Array;
  readonly startSample: number;
  readonly sampleRateHz: number;
}

export interface TtsProvider {
  synthesize(text: string, signal: AbortSignal): AsyncIterable<SynthesizedAudioChunk>;
}

export async function* synthesizeSpeech(
  provider: TtsProvider,
  text: string,
  signal: AbortSignal,
): AsyncGenerator<SynthesizedAudioChunk, void, void> {
  signal.throwIfAborted();
  if (typeof text !== "string" || !text.trim()) throw new TypeError("Expected nonblank text to synthesize");

  const stop = new AbortController();
  const request = AbortSignal.any([signal, stop.signal]);
  let upstream: AsyncIterator<SynthesizedAudioChunk> | undefined;
  let rejectRead: ((reason: unknown) => void) | undefined;
  function release() {
    const iterator = upstream;
    upstream = undefined;
    return iterator?.return?.();
  }
  function onAbort() {
    rejectRead?.(request.reason);
    // A stalled provider may never settle return(). Preserve the original failure.
    void Promise.resolve().then(release).catch(() => {});
  }

  request.addEventListener("abort", onAbort, { once: true });
  try {
    const reader = provider.synthesize(text, request)[Symbol.asyncIterator]();
    upstream = reader;
    while (true) {
      request.throwIfAborted();
      const item = await new Promise<IteratorResult<SynthesizedAudioChunk>>((resolve, reject) => {
        rejectRead = reject;
        reader.next().then(resolve, reject);
      });
      rejectRead = undefined;
      request.throwIfAborted();
      if (item.done) {
        upstream = undefined;
        return;
      }
      yield item.value;
    }
  } catch (cause) {
    stop.abort(cause);
    throw cause;
  } finally {
    rejectRead = undefined;
    request.removeEventListener("abort", onAbort);
    if (upstream && !request.aborted) {
      stop.abort();
      await release();
    }
  }
}
