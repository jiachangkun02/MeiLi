export interface ChatMessage {
  readonly role: "system" | "user" | "assistant";
  readonly content: string;
}

export type LlmFinishReason = "stop" | "length" | "content_filter";

export type LlmEvent =
  | { readonly type: "text"; readonly text: string }
  | { readonly type: "finish"; readonly reason: LlmFinishReason };

export interface LlmProvider {
  generate(messages: readonly ChatMessage[], signal: AbortSignal): AsyncIterable<LlmEvent>;
}

export type LlmErrorCode = "connection_failed" | "protocol_error" | "provider_error";

export class LlmError extends Error {
  readonly code: LlmErrorCode;
  readonly status?: number;

  constructor(code: LlmErrorCode, message: string, options?: ErrorOptions & { status?: number }) {
    super(message, options);
    this.name = "LlmError";
    this.code = code;
    this.status = options?.status;
  }
}
