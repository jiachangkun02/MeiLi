/** Mono signed PCM16 at 16 kHz. startSample is relative to this stream's first sample. */
export interface PcmChunk {
  readonly samples: Int16Array;
  readonly startSample: number;
  readonly sampleRateHz: 16000;
}

/** A final commits one segment. The iterator may produce further segments before EOF. */
export type TranscriptEvent =
  | { readonly type: "partial"; readonly text: string }
  | { readonly type: "final"; readonly text: string };

export interface AsrProvider {
  transcribe(audio: AsyncIterable<PcmChunk>, signal: AbortSignal): AsyncIterable<TranscriptEvent>;
}

export type AsrErrorCode = "connection_failed" | "protocol_error" | "invalid_audio";

/** Provider failure. Callers may branch on code. Abort and source errors retain their identity. */
export class AsrError extends Error {
  readonly code: AsrErrorCode;

  constructor(code: AsrErrorCode, message: string, options?: ErrorOptions) {
    super(message, options);
    this.name = "AsrError";
    this.code = code;
  }
}
