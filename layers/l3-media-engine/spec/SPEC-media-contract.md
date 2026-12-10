# Specify · media-contract

模块 ID `media-contract`，无模块依赖。[已确认的能力图](../../../spec/CAPABILITY-MAP.md)

## 目标

定义本地源、处理节点、运行时和内存输出共用的 C++20 帧与端口。调用方能从类型和返回值判断谁持有帧、操作何时成功、数据何时结束，以及该如何处理中止。公共头文件只使用 C++20 类型。

## 帧合同

| 项目 | 必须遵守的行为 |
|---|---|
| 音频 | 内存样本为交错的 `std::int16_t`，每声道样本数从 `samples.size() / channels` 得到。v0 为 48 kHz 单声道，常规每块 960 样本，允许 1–960 样本以保留不足 20 ms 的尾块。WAV 等字节接口由适配器处理小端格式。 |
| 视频 | I420 的 Y/U/V 三平面，宽高为正偶数，最大 1280×720。每平面 stride 不小于有效宽度，payload 长度等于 stride 乘平面高度。每帧实际分配的有效载荷预算为 1,382,400 B，含 padding。乘加以前先做上溢检查。 |
| 序号与缺口 | 每条逻辑流从 0 开始按入口顺序编号。入口缓冲为淘汰保留缺口，`dropped_before` 随下一帧交付。计数只代表本框架已观察到并在该入口丢弃的帧。节点主动丢帧由运行时单独统计。 |
| 媒体时间 | PTS 和时长以整数微秒表示，未知用 `std::nullopt`。已知 PTS 在同一时钟域的单路内非递减。已知时长必须为正，音频从样本数和采样率换算。共享时钟域的标识随流配置提供，只有同域时间可直接比较。本机单调时钟负责超时和队列等待时长。 |
| 所有权 | 帧拥有自己的 payload，跨队列和端口只移动帧。借用输入在调用返回前复制到自有存储。处理节点可修改已接管的 payload，向同步函数传递只读 `std::span` 时，视图只在该次调用内有效。 |

合成时间按累计样本数或帧序号换算，避免累加固定的舍入值。例如 30 fps 的第 `i` 帧 PTS 为 `floor(i × 1,000,000 / 30)` 微秒。帧校验放在适配器入口与第三方处理器产出边界。超出 v0 格式范围返回 `unsupported_format`，字段自相矛盾返回 `invalid_frame`。

## 接口与代码风格

C++ 类型用 PascalCase，函数和字段用 snake_case。使用拥有资源的 RAII 类型和具名错误。下面是公共头文件的签名基线。

```cpp
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace media {

using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
using Microseconds = std::chrono::microseconds;

enum class ErrorCode {
  invalid_config, invalid_frame, unsupported_format, invalid_state,
  capacity_exceeded, operation_aborted, deadline_exceeded,
  adapter_failed, processor_failed, no_output,
};

struct Error {
  ErrorCode code;
  std::string detail;
};

template <class T> using Result = std::variant<T, Error>;
using Status = Result<std::monostate>;
[[nodiscard]] inline Status ok() noexcept;
[[nodiscard]] constexpr std::string_view error_code_name(ErrorCode code) noexcept;

struct EndOfStream {};
template <class F> using ReadResult = std::variant<F, EndOfStream, Error>;

enum class StopMode { drain, discard };
enum class NativeTail { cleared, unknown };

struct Operation {
  std::stop_token stop;
  Deadline deadline = Deadline::max();
};

class PortEvents {
 public:
  virtual ~PortEvents() = default;
  virtual void report_failure(Error error) noexcept = 0;
};

struct OpenContext {
  Operation operation;
  std::weak_ptr<PortEvents> events;
};

struct FrameMeta {
  std::uint64_t sequence = 0;
  std::optional<Microseconds> pts;
  std::optional<Microseconds> duration;
  std::uint64_t dropped_before = 0;
};

struct AudioFrame {
  AudioFrame() = default;
  AudioFrame(AudioFrame&&) noexcept = default;
  AudioFrame& operator=(AudioFrame&&) noexcept = default;
  AudioFrame(const AudioFrame&) = delete;
  AudioFrame& operator=(const AudioFrame&) = delete;

  FrameMeta meta;
  std::uint32_t sample_rate_hz = 48'000;
  std::uint32_t channels = 1;
  std::vector<std::int16_t> samples;
};

struct VideoPlane {
  std::size_t stride = 0;
  std::vector<std::uint8_t> bytes;
};

struct VideoFrame {
  VideoFrame() = default;
  VideoFrame(VideoFrame&&) noexcept = default;
  VideoFrame& operator=(VideoFrame&&) noexcept = default;
  VideoFrame(const VideoFrame&) = delete;
  VideoFrame& operator=(const VideoFrame&) = delete;

  FrameMeta meta;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::array<VideoPlane, 3> planes_i420;
};

[[nodiscard]] Status validate_frame(const AudioFrame& frame);
[[nodiscard]] Status validate_frame(const VideoFrame& frame);
std::size_t payload_bytes(const AudioFrame& checked_frame) noexcept;
std::size_t payload_bytes(const VideoFrame& checked_frame) noexcept;

template <class F>
class FrameSource {
 public:
  virtual ~FrameSource() = default;
  [[nodiscard]] virtual Status open(OpenContext context) = 0;
  [[nodiscard]] virtual ReadResult<F> read(Operation op) = 0;
  virtual void seal() noexcept = 0;
  virtual void interrupt() noexcept = 0;
  [[nodiscard]] virtual Status close(Operation op) = 0;
};

template <class F>
class Processor {
 public:
  virtual ~Processor() = default;
  [[nodiscard]] virtual Result<std::optional<F>> process(F frame, Operation op) = 0;
};

template <class F>
class FrameSink {
 public:
  virtual ~FrameSink() = default;
  [[nodiscard]] virtual Status open(OpenContext context) = 0;
  [[nodiscard]] virtual Status write(F frame, Operation op) = 0;
  [[nodiscard]] virtual Status drain(Operation op) = 0;
  virtual void interrupt() noexcept = 0;
  [[nodiscard]] virtual Result<NativeTail> discard(Operation op) = 0;
  [[nodiscard]] virtual Status close(Operation op) = 0;
};

}  // namespace media
```

### 错误与结果

`Error` 是 MeiLi 的领域错误，`ErrorCode` 供代码分支，`detail` 是自有的诊断文本。写日志或报告时可用 `error_code_name(code)` 取得稳定的 ASCII 名称，已知码的名称与下表拼写一致，未识别的枚举值返回 `"unknown"`。调用方按 `code` 判断，诊断文本可以随版本和底层库变化。[公共声明](../include/media/error.hpp)

| 返回类型 | 调用双方的约定 |
|---|---|
| `Result<T>` | 成功返回 `T`。检测失败用 `std::get_if<Error>(&result)`，否则可取出成功值。转交失败时保留原有的 `code` 和 `detail`。 |
| `Status` | 表示无需携带数据的操作结果。生产代码显式写 `return ok();`。兼容原有的 `Status{}` 成功语义。 |
| `ReadResult<F>` | 分别处理帧 `F`、正常流结束 `EndOfStream` 和 `Error` 三种结果。空队列的等待超时返回 `deadline_exceeded`，取消返回 `operation_aborted`。 |
| `Result<std::optional<F>>` | 成功值可以是空的。例如处理器主动丢帧，或 `Vp8Decoder::decode_next` 已消费不可见参考帧。调用方继续处理下一帧。 |

创建失败时写 `Error{code, detail}`。公开的结果返回函数标记 `[[nodiscard]]`，调用方检查结果或直接返回给上层。析构等只能尽力清理的路径可显式转为 `void`。会话在调用端口和处理器的边界分别把抛出的异常转换为 `adapter_failed` 和 `processor_failed`，会话报告保留首个故障。[会话实现](../src/media_session/session.cpp)

| 错误码 | 适用条件与现有例子 |
|---|---|
| `invalid_config` | 创建或初始化参数不满足约束，例如缓存容量为零、Opus 码率越界。 |
| `invalid_frame` | 输入帧或编码数据无法按其声明解释，例如 PCM 时长与样本数矛盾、VP8 帧头截短。 |
| `unsupported_format` | 输入的媒体格式超出本接口支持范围，例如 PCM 采样率或 I420 尺寸超出帧契约。 |
| `invalid_state` | 在当前生命周期阶段无法执行请求，例如封口后继续提交或在预测帧前缺少关键帧。 |
| `capacity_exceeded` | 当前操作超过缓冲或载荷限额，例如单帧占用超过队列容量。 |
| `operation_aborted` | 当前操作被取消或端口被中断。 |
| `deadline_exceeded` | 在操作的单调时钟截止时间前未完成。 |
| `adapter_failed` | 端口、适配器或会话启动设施报告执行故障，例如源端口抛出异常。 |
| `processor_failed` | 处理器、编解码或重采样内部执行失败，或处理器违反输出契约。 |
| `no_output` | 兼容接口 `Vp8Decoder::decode` 已消费合法的不可见参考帧，本次没有显示图像。保留解码器状态，继续提交下一帧。 |

这里借鉴 Folly `Expected` 显式构造失败、取值前先区分结果分支的约定。MeiLi 使用 `Error{...}` 选择 `std::variant` 的失败分支，原有调用仍可用 `std::get_if` 和 `std::visit`。[Folly makeUnexpected](https://github.com/facebook/folly/blob/5b47ae4a27477c59c313c6c2212ddb5665919d69/folly/Expected.h#L108-L130) · [Folly hasValue 与 hasError](https://github.com/facebook/folly/blob/5b47ae4a27477c59c313c6c2212ddb5665919d69/folly/Expected.h#L1095-L1101)

### 操作语义

- `open()` 准备本地 I/O，调用方可以关闭已部分打开的端口。首帧或本地读端开始消费属于运行阶段。端口实例由一个会话独占。
- `read()` 只由一个消费线程调用。正常 EOS 持续返回 `EndOfStream`。源端 `seal()` 停止接纳新的帧并唤醒读取，保留已接纳的存量。读者观察正常 EOS 前，致命源错误丢弃存量并锁存错误。后台发现致命错误时还通过 `PortEvents` 唤醒会话，覆盖工作线程正在写入的情况。
- `process()` 接管一帧并返回同类型的一帧、空值或错误。保留原有序号、时序、样本数或画面尺寸。空值表示节点主动丢帧。处理器的阻塞等待遵守 `Operation` 的协作式停止和时限。
- `payload_bytes()` 接收已校验的帧，给出 payload 容器的已分配容量，以字节计，包含行 padding 和保留容量。队列预算用此值。音频缓冲的时长预算用样本数和采样率计算。
- `write()` 转移帧的所有权。成功表示适配器已接管本次提交。写入统计在确认后更新。已取消而未确认的写入返回 `operation_aborted`。
- `drain()` 等已接纳输出到达适配器公布的本地完成边界。控制线程可以并发调用 `interrupt()`，该函数只关入口闸门并唤醒等待者，不在锁内调用用户代码或等待回调。会话确认进行中的端口调用已结束后执行 `discard()`，清理可控缓冲。原生尾部不可证实时返回 `NativeTail::unknown`。没有终止确认时会话不能提前发布完成报告。
- `close()` 做最终回收，支持失败后的再次清理，任何实际资源只释放一次。预期 I/O 失败使用 `Error`，第三方异常在适配器或线程入口转为可诊断的错误。

## 结构与命令

- 公共声明放在 `include/media/{frame,port,error}.hpp`，帧校验放在 `src/media_contract/frame.cpp`。
- 契约和编译期约束放在 `tests/media_contract/`，由 CTest 注册。默认构建使用 C++20 和标准库。

在项目根目录执行以下命令。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^(media_contract|media_error\.)'
```

## 边界与验收

**固定约束**　校验外部格式，显式交接所有权，消费端按已公布的结果类型处理 EOS 和错误。

**变更需复核**　变更时间单位、帧内存模型或任何操作的成功含义时先更新使用该合同的模块规格。

**v0 排期之后**　压缩媒体包、GPU 持有的跨设备帧、共享扇出帧与稳定插件 ABI。

| 验收 ID | 通过条件 |
|---|---|
| CON-01 | 960 样本的正常帧和小于 960 样本的尾帧通过。空音频、超长音频、错误采样率/声道按公布的错误码失败。 |
| CON-02 | 640×360 I420 的三个平面通过。奇数尺寸、过小 stride、长度不匹配、大小乘法溢出和超预算按公布的错误码失败。 |
| CON-03 | 编译期验证两种帧均可移动且不可复制。本地借用输入调用结束后覆盖原 PCM 与 I420 内存，已入队数据保持一致。 |
| CON-04 | 一秒合成音视频中的 PTS 按累计序号计算，接受未知 PTS，拒绝已知时长 ≤ 0。两路共钟测试覆盖 50 个音频块和 30 个视频帧，最后一块结束在 1,000,000 微秒。 |
| CON-05 | 通用契约测试能区分 EOS、端口失败、取消写入和接纳确认。没有确认的写入未增加成功计数。 |
| CON-06 | `ok()` 与默认 `Status{}` 都表示成功。错误传播保留错误码与诊断文本，每个已公布错误码及未知值都得到约定的名称。 |

帧移动和借用边界参考 TEN。借用生命周期的源码对照见 VideoSDK C++ 头文件。[TEN 扩展接帧](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/core/include/ten_runtime/binding/cpp/detail/extension.h#L236-L273) · [VideoSDK 帧合同](https://github.com/videosdk-live/videosdk-rtc-cpp-sdk/blob/v0.0.1-beta.6/include/videosdk/Meeting.hpp#L167-L192)

**规格状态**　见[实施计划](../../../tasks/plan.md)。
