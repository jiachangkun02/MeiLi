# L5 Conversation Engine

本层以 TypeScript 管理 VAD、基于静音的提交和自动打断。公共入口为 `runVoiceConversation` 和 Linux 设备入口 `runAlsaVoiceConversation`。[规格与测试入口](spec/SPEC-voice-interruption.md)

处理“何时轮到谁说话”时，在本层描述输入事件、会话状态变化及发出的控制命令。用可重放的事件序列验证说话、静音、合成中打断和迟到结果。模型流接口来自 L4，实际设备 I/O 交给原生层。

每个麦克风流独占 VAD 状态。捕获与 VAD 应能在模型写入、历史确认和扬声器排空期间继续。打断时先停止旧播放，再按设备报告的本轮已播样本数请求修剪；验证触发语音的前缀和确认期间的新样本都能到达同一 L4 会话。原生设备和模型用例沿用同一套话轮控制。
