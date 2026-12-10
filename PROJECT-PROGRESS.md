# MeiLi 项目进度

更新于 2026-12-10。当前交付覆盖 L1–L3 原生底座、Node-API 语音绑定、L4 模型接口，以及 L5 VAD 和自动打断的已验收部分。

| 层 | 当前进度 |
|---|---|
| L1 Core Runtime | 有界事件循环、工作线程、缓冲池和 Linux IPC。[接口与测试](layers/l1-core-runtime/AGENTS.md) |
| L2 Transport | ALSA 采集与播放、Boost.Beast WebSocket、WebRTC RTP 与 DataChannel、UDP SIP 和 PCMU RTP。播放端提供停止及已播位置。[传输规格](layers/l2-transport/AGENTS.md) |
| L3 Media Engine | PCM/I420、媒体端口与会话、基础 DSP、libsoxr 重采样、Opus/PCMU/VP8 编解码和语音成帧。[媒体规格](layers/l3-media-engine/AGENTS.md) |
| Language Binding | Node-API 连接原生采集、重采样、播放与 TypeScript。麦克风控制请求通过 Google Protobuf 编码。[绑定构建](README.md#本地流式语音识别) |
| L4 Model Interface | 流式 ASR、TTS、文本 LLM，以及 OpenAI Realtime 的单轮、多轮与按已播样本截断。Vision 待开发。[模型接口](layers/l4-model-interface/AGENTS.md) |
| L5 Conversation Engine | WebRTC VAD 检测发言及尾静音。用户抢话时停播、按设备已播位置修剪模型历史，再提交同一句话。外放回声消除（AEC）已做上游对照与模块加载验证，暂停在接入之前。恢复时用同一条播放回灌链路验证纯回声持续播放和用户叠加发言打断，再运行真实模型。语义话轮结束待开发。[L5 规格](layers/l5-conversation-engine/spec/SPEC-voice-interruption.md) |
| L6 Graph Orchestration | 已定义层级职责。[协作约定](layers/l6-graph-orchestration/AGENTS.md) |
| L7 Application SDK | 已定义层级职责。[协作约定](layers/l7-application-sdk/AGENTS.md) |

## 验收记录

- 之前的完整 Linux 构建通过 157 项 CTest，覆盖 L1–L3、Node-API 和 L4 本地协议；L4 和 L5 的 TypeScript 常规用例分别通过 61 项和 10 项，L5 虚拟设备及转录校验通过 2 项。
- 上次 `gpt-realtime-mini` 验收中，Linux 虚拟麦克风在模型出声时触发打断。设备报告已播 2,884 个样本，OpenAI 确认取消并截断至 120 ms。同一会话继续识别抢话并复述 742。这次验收使用彼此隔离的虚拟输入和输出。[云端用例](layers/l5-conversation-engine/tests/openai_barge_in_model.test.ts)
- 本机验收范围为 Linux x86_64。真实扬声器的回声误打断、物理声卡、公网 TURN、运营商 SIP 中继、Windows 和 macOS 待验证。

[构建与运行](README.md) · [验收清单](tasks/todo.md) · [实施计划](tasks/plan.md)
