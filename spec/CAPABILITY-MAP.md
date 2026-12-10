# C++ 音视频底座能力图

C++20 媒体链在单进程处理 PCM 与 I420。L1 在 Linux x86_64 上另以独立进程验收 IPC，L2 本地音频使用 ALSA 虚拟 PCM，WebSocket 使用回环 TCP 连接验收。

| 模块 | 负责什么 | 依赖 | 验收 |
|---|---|---|---|
| [L1 事件循环](../layers/l1-core-runtime/spec/SPEC-event-loop.md) | 接纳跨线程任务、在指定线程顺序执行并响应停止 | C++20 线程库、Rigtorp SPSCQueue | 核对接纳与执行的任务、顺序、线程、队满拒绝及停止排空 |
| [L1 线程与生命周期](../layers/l1-core-runtime/spec/SPEC-loop-thread.md) | 运行专属事件线程、排空、等待退出并传递异常 | L1 事件循环、标准线程库 | 多调用方等待、回调内停止、析构与末个所有者释放 |
| [L1 内存池](../layers/l1-core-runtime/spec/SPEC-buffer-pool.md) | 创建容量固定的字节块、租借、跨线程归还 | Boost.Pool | 两个线程交接后核对内容，耗尽、移动、清零、归还可见 |
| [L1 本地 IPC](../layers/l1-core-runtime/spec/SPEC-ipc.md) | 双向传递有界控制消息、唤醒阻塞收发 | Linux Unix 域顺序分组套接字 | 子进程往返、空包、EOF、关闭、阻塞读写与错误输入 |
| [L2 WebRTC](../layers/l2-transport/spec/SPEC-rtc.md) | 在对等连接间协商并传输 RTP 媒体、可靠有序的数据消息 | libdatachannel，可选 | 本地 ICE/DTLS 对端核对 SCTP 消息、SRTP 媒体和关闭 |
| [L2 SIP](../layers/l2-transport/spec/SPEC-sip.md) | 直拨、应答、取消、拒接和结束 UDP SIP 通话 | Sofia-SIP，可选 | 两端对话交接 SDP，核对建立、拒绝及挂断事件 |
| [L2 SIP 音频](../layers/l2-transport/spec/SPEC-sip-rtp.md) | 按 SDP 中的 IPv4 地址收发 RTP/AVP PCMU | libre，可选 | SIP 建立通话后双向收发音频字节，独立 UDP 对端核对包头及时间戳 |
| [L2 WebSocket](../layers/l2-transport/spec/SPEC-websocket.md) | 在 TCP 上建立 WebSocket 连接、收发文本和二进制消息、执行关闭握手 | Boost.Beast / Asio，可选 | 本地独立对端核对握手、消息类型、顺序和关闭，区分传输故障 |
| [L2 本地音频采集](../layers/l2-transport/spec/SPEC-alsa-capture.md) | 从 Linux PCM 设备读取到调用方缓冲并返回有效样本数 | ALSA lib，可选 | 核对分段读取的实际内容、短读的缓冲边界、错误与关闭 |
| [Node 麦克风采集](../layers/l4-model-interface/spec/SPEC-streaming-asr.md#麦克风采集) | 原生线程采集、重采样，向 TS 交付独立的 16 kHz PCM 帧 | Node-API、ALSA、libsoxr、Google Protobuf | 虚拟设备逐样本比对，核对队列溢出、取消和关闭后释放设备 |
| [L2 本地音频播放](../layers/l2-transport/spec/SPEC-alsa-playback.md) | 向 Linux PCM 设备写入 48 kHz 单声道 S16 样本 | ALSA lib，可选 | 用真实 ALSA 插件回读样本并验证排空、错误路径 |
| [L3 重采样](../layers/l3-media-engine/spec/SPEC-audio-resampler.md) | 单声道 S16 流式采样率转换与排空 | libsoxr，可选 | 按总采样数、频率与短尾验收 |
| [L3 语音成帧](../layers/l3-media-engine/spec/SPEC-speech-framer.md) | 为 ASR 提供 16 kHz 输入，为 Realtime 提供 24 kHz 输入，为 TTS 提供 48 kHz 播放帧 | L3 重采样器 | 验证连续样本与整帧，正常结束交付真实短尾 |
| [L4 流式 ASR](../layers/l4-model-interface/spec/SPEC-streaming-asr.md) | 按序交付临时文字与分段定稿 | TypeScript，48 kHz 来源可用 Node-API | 本地回环验证 EOF、提前断开和取消，另可用 Vosk 运行真实识别 |
| [L4 流式 LLM](../layers/l4-model-interface/spec/SPEC-streaming-llm.md) | 从多轮对话逐段交付文本与结束原因 | TypeScript，HTTP/SSE | 真实回环连接核对增量、取消、异常断线和并发调用隔离 |
| [L4 流式 TTS](../layers/l4-model-interface/spec/SPEC-streaming-tts.md) | 拉取合成器输出，连接原生播放成帧 | TypeScript，转成 48 kHz 时使用 Node-API | 检查首帧在上游结束前可读、音高与电平、样本时钟和结束行为 |
| [L4 Realtime](../layers/l4-model-interface/spec/SPEC-realtime.md) | 双向音频、同会话连续话轮、按已播样本打断与修剪模型历史 | TypeScript、OpenAI GA WebSocket、L3 16→24 kHz 成帧 | 本地对端核对协议与迟到事件隔离，云端用例核对跨轮记忆、取消确认和中断后续聊 |
| [L5 自动打断](../layers/l5-conversation-engine/spec/SPEC-voice-interruption.md) | 持续检测麦克风语音、按设备已播位置停止当前回复、保留抢话并提交下一轮 | WebRTC VAD、ALSA 采集与播放、L4 Realtime 会话 | 开口时停播，核对服务端确认的截断位置和后续语音回复 |
| [L3 音频编解码](../layers/l3-media-engine/spec/SPEC-audio-codec.md) | PCM 与 Opus、PCMU 包之间转换 | libopus、librem，可选 | 验证样本数、时钟、编码内容与远端解码音频 |
| [L3 视频编解码](../layers/l3-media-engine/spec/SPEC-video-codec.md) | I420 与 VP8 帧之间转换 | libvpx，可选 | 通过尺寸、亮度与关键帧检查解码结果 |
| [媒体契约](../layers/l3-media-engine/spec/SPEC-media-contract.md) | 帧内存、格式、时间、所有权和端口结果 | C++20 标准库 | 正常帧、错误输入、移动和本地接纳 |
| [有界缓冲](../layers/l3-media-engine/spec/SPEC-media-buffer.md) | 容量、背压、淘汰、EOS、失败与唤醒 | 媒体契约 | 对照序号、缺口与占用，检查竞争后的结果 |
| [会话运行时](../layers/l3-media-engine/spec/SPEC-media-session.md) | 音视频独立工作、串行节点、启动、排空与回收 | 媒体契约、有界缓冲 | 逐帧检查处理值，注入阻塞与关闭失败 |
| [本地媒体端口](../layers/l3-media-engine/spec/SPEC-local-ports.md) | 在同一进程提供可送帧的源、可读回的输出及关闭控制 | 媒体契约、有界缓冲 | 开发者用自有端口完成音视频闭环 |

LiveKit、VideoSDK 和 TEN 的源码用于比较帧流、回调内存与生命周期。项目在本地使用 C++20 工具链和线程库构建。事件循环与媒体缓冲共用仓库内的 Rigtorp SPSCQueue 头文件，各自维护队列实例与容量策略。实施顺序与验收条目见[计划](../tasks/plan.md)和[清单](../tasks/todo.md)。

设计对照可追溯到 [LiveKit 的 PCM 读取接口](https://github.com/livekit/client-sdk-cpp/blob/79d53cee75ca4e8d0ea9a8c8665ae354279474d3/include/livekit/audio_stream.h)、[VideoSDK 的借用帧回调](https://github.com/videosdk-live/videosdk-rtc-cpp-sdk/blob/v0.0.1-beta.6/include/videosdk/Meeting.hpp#L167-L192) 和 [TEN 的扩展接帧入口](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/core/include/ten_runtime/binding/cpp/detail/extension.h#L236-L273)。
