# L2 Transport · Linux ALSA 播放

`meili::transport::AlsaPlayback` 接收每声道每秒 48,000 个样本的单声道 PCM，样本类型为主机字节序的 `std::int16_t`。设备由调用方指定，如 ALSA 的 `default`、`hw:0,0` 或测试用的 `null`。本地声卡播放与文件插件均经过同一公共接口。

## 接口

公共头文件为 `transport/alsa_playback.hpp`，CMake 目标为 `alsa_playback`。Linux 上安装 ALSA 开发头、库和标准 PCM 插件配置，使用 `-DMEILI_ENABLE_ALSA=ON` 启用。未启用此选项的构建可单独使用其余框架组件。

| 操作 | 行为 |
|---|---|
| `AlsaPlayback(device)` | 同步打开设备，配置单声道 48 kHz、signed 16-bit、交错格式。设备名含内嵌空字节时抛出 `std::invalid_argument`。打开和格式协商错误通过 `std::system_error` 交付。 |
| `write(span)` | 同步提交样本，返回后调用方可复用输入内存。打开期间的空写入成功。短写只推进已接纳样本数，遇 `EINTR` 从当前位置重试。 |
| `finish()` | 阻塞等待 ALSA 排空，然后关闭设备。重复完成安全。成功完成后的任何写入均抛出 `std::logic_error`。 |
| 写入或排空失败 | 关闭当前设备，后续 `write()`、`finish()` 重报首个错误。设备下溢 `EPIPE` 和挂起等错误交给调用方判断是否重建播放，零进度写入报告 `EIO`。失败前设备可能已接纳输入前缀。 |
| 析构 | 对尚未完成的设备请求丢弃待播样本并关闭。要确认排空成功，应显式调用 `finish()`。 |

调用方串行使用设备，包括停止和释放。阻塞模式在所属工作线程上运行。打断场景以 `Mode::nonblocking` 打开设备，`try_write()` 返回本次接纳的前缀长度，`try_finish()` 检查排空进度。两次尝试之间可调用 `stop()`。已发生播放下溢时，非阻塞写入恢复设备并从尚未写入的位置继续。

`stop()` 在同一次调用中读取 PCM 状态与设备报告的延迟、丢弃队列并关闭设备。返回值用 48 kHz 样本计数，重复停止得到同一值。开始播放前的积压和重采样器尚未交付的尾部均从已播位置中排除。运行时的位置精度取决于 PCM 驱动的延迟测量，以及采样到执行 drop 之间的间隔。读取时钟失败时返回设备错误。[ALSA PCM 时钟与 drop](https://www.alsa-project.org/alsa-doc/alsa-lib/group___p_c_m.html)

Node 的 `openAlsaReplyPlayback(addonPath, deviceName)` 每条回复创建一个播放端。它用 L3 成帧器把 24 kHz 回复转换为 48 kHz 设备样本。等待 `write(chunk)` 完成后再写下一块，`drain()` 交付真实短尾并等待设备消费。二者在等待设备可用时均允许 `stop()`；其返回的 24 kHz 已播样本数可直接传给 `reply.interrupt()`。[Node 播放绑定](../../../bindings/node/reply_playback.ts)

## 本地验收

启用 ALSA 并完成测试构建后，运行 `ctest --test-dir build -R '^alsa_playback\.' --output-on-failure --no-tests=error`。以下用例使用系统 ALSA 的 `file` 和 `null` PCM，可在没有物理声卡的 Linux 环境执行。

| 验收 | GoogleTest 用例 | 可观察的结果 |
|---|---|---|
| ALS-01 格式与样本交付 | `configures_native_pcm_on_the_open_device`、`preserves_pcm_across_irregular_writes_and_drain` | 从真实 ALSA 设备读取协商后的采样率、声道与格式。拆分发送 16,385 个涵盖正值、负值和边界值的样本，排空后核对文件长度和每个样本。 |
| ALS-02 配置与关闭 | `rejects_writes_after_finishing_empty_stream`、`rejects_embedded_null_in_device_name`、`reports_unknown_device_at_open` | 验证空流排空、重复完成、关闭后写入、无效设备名和打开失败。 |
| ALS-03 短写与错误 | `retries_short_write_and_interrupted_transfer_at_correct_offset`、`failed_write_remains_visible_to_finish`、`failed_drain_remains_visible_to_repeated_finish` | 独立测试程序在 ALSA 调用处限制每次写入至 3 帧并插入 `EINTR`，对实际接纳的样本核对顺序。注入 `EPIPE`、零进度与排空失败，验证原始错误及后续可观察的终态。 |

ALS-04 覆盖设备释放。`unfinished_destructor_drops_then_closes_device` 验证未完成时析构依次 drop、close。`close_error_persists_without_releasing_device_twice` 在真实设备关闭后注入错误，验证显式完成依次 drain、close，重复完成、写入及析构均不会再次释放设备，后续调用保持相同错误码。

样本切分和恢复原始序列的断言参考 LiveKit 的 AudioByteStream 测试。停止后重新打开输出文件并检查内容的测试顺序参考 VideoSDK RTC 使用的 vsaiortc 媒体测试。[LiveKit 样本保真测试](https://github.com/livekit/agents/blob/503332fe0ac1b573a1bfa5989567afe35f72de01/tests/test_audio_byte_stream.py#L10-L32) · [vsaiortc 录音读回测试](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_contrib_media.py#L665-L679)

设备配置、写入帧数和排空语义以 ALSA 官方接口为准。[ALSA 写入接口](https://github.com/alsa-project/alsa-lib/blob/v1.2.6.1/src/pcm/pcm.c#L1536-L1575) · [ALSA 设备参数](https://github.com/alsa-project/alsa-lib/blob/v1.2.6.1/src/pcm/pcm.c#L8603-L8673) · [ALSA 排空接口](https://github.com/alsa-project/alsa-lib/blob/v1.2.6.1/src/pcm/pcm.c#L1330-L1357)
