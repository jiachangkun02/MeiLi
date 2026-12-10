# 本地实施与验收清单

这些编号来自[模块规格](../spec/CAPABILITY-MAP.md)。原生与跨层项对应 CTest，可用 `-R` 筛选。纯 TypeScript 项在 L4 目录执行 npm 测试。

- [x] **C1/C2 · 媒体契约**。`media_contract_frames` 覆盖 CON-01、02、04 和 CON-03 的移动约束；`local_ports_borrowed` 补充源内存改写，`local_ports_egress` 与 `local_loopback_input_failure` 核对 CON-05 的接纳、失败、取消、EOS 与写入计数。
- [x] **B1/B2 · 有界缓冲**。七个 `media_buffer.*` 用例覆盖 BUF-01 至 BUF-06，验证容量、拒绝时的存量、取消、封口、首错与移动顺序。`media_buffer.parallel_reader_and_eviction` 专门覆盖两个写线程和读线程争用单槽队列。单路输入已结束时的迟到错误有跨模块回归。
- [x] **S1/S2/S3 · 会话运行时**。`media_session_1` 至 `media_session_9` 对应 SES-01 至 SES-09，包括部分启动回滚、单路 EOS、故障唤醒、排空升级、等待超时和释放重试。
- [x] **LOC-01 至 LOC-03 · L3 进程内端口**。`local_ports_borrowed`、`local_ports_ingress`、`local_ports_egress` 对应 LOC-01 至 LOC-03；`local_ports_notification_close` 固定通知仍在执行时关闭、取消及重试的时序。
- [x] **E1 · 本地闭环**。`local_loopback` 覆盖 LOC-04，核对两路共计一秒的每个样本、像素、序号、PTS 和 EOS。`local_loopback_input_failure` 与 `local_loopback_late_input_failure` 分别覆盖有效的在途故障和已经结束的输入迟到报告。
- [x] **LOC-05 · 队列快照**。`local_ports_input_queue_stats`、`local_ports_output_queue_stats` 核对逐端点的积压、淘汰、拒收、读出与清除。`local_loopback_live_queue_stats` 通过同一条运行中的音频链路，交叉验证两线程送帧后的输入淘汰数、输出序号和会话计数。
- [x] **EVT-01 至 EVT-04 · L1 Event Loop**。八个 `event_loop.*` 用例覆盖两种空闲唤醒、停止时的在途回调、小容量队列多次绕回、投递与停止竞争、两个线程争抢执行权、提前停止、异常排空和捕获对象释放。[用例与验收对照](../layers/l1-core-runtime/spec/SPEC-event-loop.md#本地验收)
- [x] **THR-01 至 THR-05 · L1 线程与生命周期**。[LoopThread 用例](../layers/l1-core-runtime/spec/SPEC-loop-thread.md#本地验收)验证停止、并发回收、异常、回调内释放所有者、等待线程退出，以及退出清理期间创建并等待新的工作线程。
- [x] **MEM-01 至 MEM-05 · L1 内存**。[BufferPool 用例](../layers/l1-core-runtime/spec/SPEC-buffer-pool.md#本地验收)验证有界分配、对齐、块间隔离、移动与跨线程归还。
- [x] **L1 Linux IPC**。[IpcChannel 用例](../layers/l1-core-runtime/spec/SPEC-ipc.md)验证新进程收发、空包和 EOF、容量、所有权、异常记录及本地中断。
- [x] **L1 组合验收**。`runtime_pipeline.worker_exchanges_leased_bytes_with_child_and_returns_slot` 通过公共接口投递工作，在线程中把有界池的字节交给子进程，核对变换后的应答、池槽归还和退出状态。
- [x] **L2 Linux ALSA 播放**。启用 `MEILI_ENABLE_ALSA` 后运行 `alsa_playback.*`，通过 ALSA 虚拟 PCM 读回分块写入的样本并检查排空，再注入短写、中断与设备失败。[播放端规格](../layers/l2-transport/spec/SPEC-alsa-playback.md)
- [x] **L2 Linux ALSA 采集**。`alsa_capture.*` 验证样本数与内容、短读及关闭行为，L2 分层测试覆盖采集与播放。[采集规格](../layers/l2-transport/spec/SPEC-alsa-capture.md)
- [x] **L2 WebSocket**。启用 `MEILI_ENABLE_WEBSOCKET` 后运行 12 个 `websocket.*` 用例。回环对端核对 HTTP 101、双向消息、分片、关闭码 1000 和 1009，以及拒绝升级、TCP 断线和对端迟迟不关闭时的结果。[WebSocket 规格与验收](../layers/l2-transport/spec/SPEC-websocket.md#本地验收)

- [x] **L2 WebRTC 与 DataChannel**。`rtc.*` 经回环 ICE、DTLS 和 SRTP 检查媒体 RTP、可靠有序的 SCTP 文本与二进制消息、协商失败及关闭唤醒。[RTC 规格](../layers/l2-transport/spec/SPEC-rtc.md)
- [x] **L2 SIP 通话与 RTP 音频**。`sip.*` 覆盖直拨、接听、拒接、取消和挂断。`sip_rtp.*` 从实际 SDP 建立双向 PCMU 媒体，核对时间戳、序号与对端地址。[SIP 规格](../layers/l2-transport/spec/SPEC-sip.md) · [RTP 规格](../layers/l2-transport/spec/SPEC-sip-rtp.md)
- [x] **L3 流式重采样与编解码**。`resampler.*` 核对采样数、频率和排空。`audio_codec.*` 验证 Opus 有声包、丢包恢复和 PCMU 码点。`video_codec.*` 核对 VP8 关键帧、预测帧、图像与变更尺寸后的输出。[L3 模块与验收](../layers/l3-media-engine/AGENTS.md)
- [x] **L2/L3 跨层通话**。`transport_media.*` 将重采样后的 Opus、SIP 协商的 PCMU 和小幅 VP8 图像送过真实本地端点，验证接收端实际解码出来的音频和图像。[跨层用例](../layers/l3-media-engine/tests/transport_integration/transport_test.cpp)

- [x] **L3 / L4 流式识别**。原生 `SpeechFramer`、Node-API 和 `l4.native_asr` 检查 48→16 kHz 语音流。L4 回环测试核对识别协议、取消与收尾；真实模型可单独运行。[识别规格](../layers/l4-model-interface/spec/SPEC-streaming-asr.md)
- [x] **L3 / L4 流式合成输出**。`npm test` 覆盖合成调用和释放，`l4.native_tts` 连接 TypeScript 和真实 C++ 成帧器。验证输入仍打开时输出可读，音高、电平、总时长和尾帧与输入一致。[合成规格](../layers/l4-model-interface/spec/SPEC-streaming-tts.md)

- [x] **L4 流式文本生成**。在 L4 目录运行 `npm test`，回环 HTTP 用例从包的公共入口核对多轮输入、增量文本、结束原因、取消、错误映射与并发隔离。[规格](../layers/l4-model-interface/spec/SPEC-streaming-llm.md)

- [x] **L4 Realtime 双向会话**。公共入口的本地用例验证独立收发、结束输入后排空回复、背压、握手与流中取消、断线及会话隔离。`l4.native_realtime` 通过真实 C++ 成帧和回环提供商核对音调与短尾。[规格与用例](../layers/l4-model-interface/spec/SPEC-realtime.md)
- [x] **OpenAI Realtime 单轮语音**。`l4.openai_realtime` 在本机核对 GA WebSocket 协议与实际 16→24 kHz 重采样。`npm run test:openai-realtime` 单独调用云端模型，从回复转录核对输入的三个数字并检查回传 PCM 音量和连续性。[云端用例](../layers/l4-model-interface/tests/openai_realtime_model.test.ts)
- [x] **OpenAI Realtime 连续话轮与打断**。`l4.openai_realtime_turns` 用本地 WebSocket 核对同连接、回复归属、积压事件清除、已播位置与服务端确认。`npm run test:openai-realtime-turns` 在同一云端会话复述 742、回忆 4、打断长回复并再度复述 742。[多轮用例](../layers/l4-model-interface/tests/openai_realtime_turns_model.test.ts)
- [x] **L5 麦克风 VAD 自动打断**。实时采集开口后停止播放，按设备报告的已播样本修剪模型历史，并把保留的完整发言送入同一会话。先运行本地 `npm test` 与 `npm run test:devices`，再用 `npm run test:openai` 验收真实模型。[验收规格](../layers/l5-conversation-engine/spec/SPEC-voice-interruption.md)

在工程根目录执行基础构建的全量检查。全部原生后端的开关与依赖见 [README](../README.md)。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error
```
