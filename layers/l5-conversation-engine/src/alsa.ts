import type { RealtimeConversation } from "@meili/model-interface";
import { captureMicrophone } from "../../../bindings/node/microphone_capture.ts";
import { openAlsaReplyPlayback } from "../../../bindings/node/reply_playback.ts";
import { runVoiceConversation, type VoiceEvent } from "./conversation.ts";

export interface AlsaVoiceOptions {
  addonPath: string;
  provider: { openConversation(signal: AbortSignal): Promise<RealtimeConversation> };
  microphoneDevice?: string;
  speakerDevice?: string;
  onEvent?(event: VoiceEvent): void;
}

/** Run a continuous, local-VAD conversation on the specified ALSA input and output. */
export function runAlsaVoiceConversation(options: AlsaVoiceOptions, signal: AbortSignal): Promise<void> {
  return runVoiceConversation({
    openSession: active => options.provider.openConversation(active),
    microphone: active => captureMicrophone(options.addonPath, { device: options.microphoneDevice }, active),
    createPlayback: () => openAlsaReplyPlayback(options.addonPath, options.speakerDevice),
    onEvent: options.onEvent,
  }, signal);
}
