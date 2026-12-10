# L4 Model Interface

L4 以 TypeScript 提供模型接口。公共入口导出流式 ASR、文本 LLM、TTS 和 Realtime 双向会话契约。应用按需选择提供商。[公共入口](src/index.ts) · [ASR](src/asr.ts) · [TTS](src/tts.ts)

- 增加识别提供商时，实现 `AsrProvider`。协议消息、握手和供应商错误的翻译归适配器；采样率转换与成帧归 L3。应用可以直接提供符合契约的 16 kHz PCM。
- [Vosk 适配器](src/vosk.ts)用于本地识别验收，保持独立的导入入口。应用和通用接口可以直接使用其他提供商。
- 增加文本模型时实现 `LlmProvider.generate`。按序交付文本并明确结束原因；应用消费到一半时取消，应只释放当前请求。兼容 HTTP 适配器从 `/chat-completions` 导入，用回环服务验收分块、取消和断线。[文本生成规格](spec/SPEC-streaming-llm.md)
- 增加语音合成提供商时，实现 `TtsProvider.synthesize`，按流声明实际采样率和样本起点。播放格式转换放在 L3，设备播放归 L2。
- 实现 `RealtimeProvider.open(signal)` 时，每次交付独立的音频写端和事件读端。写端收到 EOF 后允许读端继续交付尾回复。两个方向的底层操作均应响应会话取消。[双向会话规格](spec/SPEC-realtime.md)
- OpenAI 的 `/openai-realtime` 适配器要求 `apiKey` 和 `addonPath`，复用 L3 将 16 kHz 输入转为 24 kHz。多轮使用 `openConversation`，每条回复保留自己的 ID、读者和样本时钟。打断传入播放端已消费的样本数并等待确认。协议改动运行 `npm run test:native`，单轮和多轮云测分别显式运行 `npm run test:openai-realtime`、`npm run test:openai-realtime-turns`。[适配器与验收](spec/SPEC-realtime.md#openai-realtime-适配器)
- 每路识别独享一条有序流。输出一个 `final` 只提交当前片段；消费者持续迭代直至结束。L5 根据识别结果判断话轮和打断。
- 识别失败按 `AsrError.code` 分支。上游输入抛出的错误和 `AbortSignal.reason` 保持原值。通过同一个信号取消识别与采集，使正在等待输入的采集器也能退出。
- 使用 Node 24+。先从公共接口写行为测试，优先验证首个增量、自然结束时的末段、取消和意外断线。纯 L4 回环测试运行 `npm ci && npm test`，跨层和真实模型验收见规格。

[流式 ASR 规格与验收](spec/SPEC-streaming-asr.md) · [流式 TTS 规格与验收](spec/SPEC-streaming-tts.md)
