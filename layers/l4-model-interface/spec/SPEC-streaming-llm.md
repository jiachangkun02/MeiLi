# L4 流式文本生成

应用向 `LlmProvider.generate(messages, signal)` 传入有序的文本对话。每次迭代代表一个独立请求。L4 交付增量文本及结束原因，应用决定何时把文本交给 TTS。

| 可观察行为 | 契约 |
|---|---|
| 输入 | 至少一条消息，角色为 `system`、`user` 或 `assistant`，`content` 是字符串。适配器按原顺序发送消息。首次拉取时发起请求。 |
| 文本 | 每个非空文本增量产生一个 `{type: "text", text}`。保留空格、标点和 Unicode。消费者能在服务端结束前读到首段。 |
| 结束 | 成功流恰有一个 `{type: "finish", reason}`。支持自然结束 `stop`、长度限制 `length` 和内容过滤 `content_filter`。同一块同时携带文本和结束原因时，先交付文本。 |
| 取消与释放 | 外部中止保留 `signal.reason` 的原值，包括正等待网络响应时。退出迭代会关闭本次 HTTP 请求。同一提供商可以同时服务多个调用。 |
| 错误 | HTTP 非成功响应和流内提供商错误为 `provider_error`；HTTP 错误保留 `status`。网络异常断开为 `connection_failed`。无效响应、无结束原因的正常 HTTP EOF、提前出现的 `[DONE]`、工具调用或专用拒答字段输出为 `protocol_error`。出错后不重放已交付文本。 |

## Chat Completions 适配器

从包的 `/chat-completions` 子路径导入工厂，传入完整 HTTP(S) 端点和模型标识。需要身份验证的端点可传入 `apiKey`，默认使用 `Bearer`；Deepgram 使用 `authScheme: "Token"`。以下调用面向本地提供兼容接口的模型服务。

```ts
import { createChatCompletionsProvider } from "@meili/model-interface/chat-completions";

const llm = createChatCompletionsProvider({
  endpoint: "http://127.0.0.1:8080/v1/chat/completions",
  model: "local-model",
});
const signal = new AbortController().signal;
for await (const event of llm.generate([{ role: "user", content: "你好" }], signal)) {
  if (event.type === "text") process.stdout.write(event.text);
}
```

传输使用 Node 24 的 fetch 和 eventsource-parser。每个请求只接收一个候选回答，忽略角色声明、SSE 注释和纯用量统计块。单个未完成 SSE 事件的解析缓存上限为 1 Mi 字符。首个有效结束原因即可释放网络资源。[SSE 解析库](https://github.com/rexxars/eventsource-parser) · [llama.cpp 兼容端点](https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md)

## 本地验收

在本层目录执行 `npm ci && npm run typecheck && npm test`。测试在回环地址启动真实 HTTP 服务，控制响应头、增量字节、断开和结束的时机。该套件验证协议与生命周期，模型生成质量需另用实际推理服务评估。

首段交付的验收方式参考 LiveKit 的测试：先读取第一个 delta，再允许上游结束；已交付文本后断流也有独立回归。VideoSDK Agents 1.0.30 的发布包中，`videosdk/agents/inference/llm.py` 逐段交付非空文本，作为实现对照。[LiveKit 首段测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_llm_fallback.py#L481-L503) · [LiveKit 断流测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_inference_llm.py#L494-L511) · [VideoSDK 源码发行包](https://pypi.org/project/videosdk-agents/1.0.30/#files)


## 可选的 Deepgram 实测

在本层目录，测试进程可从 `DEEPGRAM_API_KEY` 读取已授权的项目密钥，从 `MEILI_SPEECH_ADDON` 读取本地构建的 Node-API 模块路径。显式运行 `npm run test:deepgram` 会发起少量真实请求。文本用例通过本层适配器访问 Think-Fast 的流式端点，该端点需要项目具备 Early Access 资格。语音用例通过 Aura 合成固定短句，经 MeiLi 的原生播放和识别成帧后交给 Nova-3 核对词序。HTTP 失败会报告状态码。[Deepgram LLM 鉴权与资格](https://developers.deepgram.com/docs/llm/getting-started) · [语音合成](https://developers.deepgram.com/reference/text-to-speech/speak-request) · [语音识别](https://developers.deepgram.com/reference/speech-to-text/listen-pre-recorded)
