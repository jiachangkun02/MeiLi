# 有界媒体缓冲规格 — v0

**模块** `media-buffer`　**状态** 见[实施计划](../../../tasks/plan.md)。目标环境为 Linux x86_64、C++20。

## 1. 目标

为实时回调转拉取和主动写入转后端拉取提供一个自有帧队列。消费者停顿时，缓冲仍守住配置的容量上限。上层必须能区分本地接纳、队列丢帧、正常结束、操作取消和适配器故障。每个异步交接边界使用一层本模块缓冲。

## 2. 构建与测试命令

以下命令在项目根目录执行。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure -R '^media_buffer'
```

## 3. 项目结构

| 路径 | 内容 |
|---|---|
| `src/media_buffer/bounded_buffer.hpp` | 私有接口、配置和接纳回执 |
| `include/media/queue_stats.hpp` | 缓冲与本地端口共用的单队列快照 |
| `src/media_buffer/bounded_buffer.cpp` | 音频与视频的队列实例、等待和终止状态 |
| `tests/media_buffer/` | CTest 容量、顺序、所有权和并发用例 |

本模块复用媒体契约的帧、`Result<T>`、`ReadResult<T>`、`Operation` 和 `Error`。环形存储私有使用 Rigtorp SPSCQueue v2.0.1，固定提交 `cd49c7cb430fbb298d981c1793c0d46348c4c9d5`，上游头文件与 MIT 许可证随仓库提供。[媒体契约](SPEC-media-contract.md) · [上游角色与同步约定](https://github.com/rigtorp/SPSCQueue/blob/cd49c7cb430fbb298d981c1793c0d46348c4c9d5/include/rigtorp/SPSCQueue.h#L32-L46)

每路队列有一个业务读者。输入允许多个线程提交，缓冲锁将它们串行为一个逻辑生产者。满队列时的写方淘汰、统计路径读取队首、控制线程清空也须持有此锁，借此与读端同步移交消费角色。帧数、字节、音频时长和序号在同一临界区更新。空队列读取或等待输出容量时使用可取消的条件变量。

## 4. 接口与行为

以下展示内部接口风格。`UpperCamelCase` 用于类型，`snake_case` 用于操作。队列状态与指标在同一临界区更新。缓冲持有自有帧，接纳与读取都移动帧。

```cpp
enum class OverflowPolicy { wait, drop_oldest };
enum class BufferSide { ingress, egress };

struct BufferLimits {
  std::size_t frames;
  std::size_t payload_bytes;
  std::optional<Microseconds> audio_time;
};

struct EnqueueAck {
  std::uint64_t sequence;
  std::uint64_t evicted;
};

struct QueueStats {
  std::size_t queued_frames;
  std::size_t queued_bytes;
  Microseconds queued_audio_time;
  Microseconds oldest_age;
  std::uint64_t accepted, read, evicted, rejected, purged;
};

template <class Frame>
class BoundedBuffer {
 public:
  [[nodiscard]] static Result<std::unique_ptr<BoundedBuffer>> create(
      BufferSide side, OverflowPolicy policy, BufferLimits limits);
  [[nodiscard]] Result<EnqueueAck> try_push(Frame frame);  // drop_oldest
  [[nodiscard]] Result<EnqueueAck> push(Frame frame, Operation op);  // wait
  [[nodiscard]] ReadResult<Frame> read(Operation op);
  void seal();
  void abort();
  void fail(Error error);
  [[nodiscard]] std::optional<Error> failure() const;
  [[nodiscard]] QueueStats stats() const;
};
```

### 容量、顺序和接纳

- 创建时固定队列方向、容量和策略。零容量或与媒体类型冲突的配置返回 `invalid_config`，调用了与策略不匹配的入队方法返回 `invalid_state`。每条队列恰有一个读者，`wait` 队列只有一个生产者。实时回调可以来自多个线程，`try_push` 在短临界区内排序，无需等待空位，临界区内不调用外部回调。帧参数按值移动，提交失败时也由本次调用回收该帧。
- 音频默认最多 5 帧、100 ms、9,600 B，时间预算按 48 kHz 每声道实际累计样本数计算，100 ms 对应 4,800 个样本。视频默认最多 2 帧、2,764,800 B。所有适用约束同时生效。字节数由媒体契约的 `payload_bytes` 计算，包含实际分配容量和 stride padding。帧先通过契约校验，放不进空队列则返回 `capacity_exceeded`。两项校验都在淘汰旧帧和分配入口序号之前完成。累加避免整数溢出。
- `wait` 在容量足够后按 FIFO 接纳。`drop_oldest` 依次移除最早帧，直到新帧满足全部约束，再接纳。接纳与淘汰属于同一次状态变更。拒绝或取消保留原有存量。入口序号从零开始，在成功接纳的临界区分配。出口保留由处理链带来的序号，按接纳顺序交付，并拒绝重复或回退。出口允许上游处理节点产生的编号间隔。
- `EnqueueAck` 确认本地接纳并报告本次淘汰数。队列把自身淘汰的帧数和被淘汰帧已经携带的丢弃标记转记到下一条交付帧的 `meta.dropped_before`。头部尚无存量时将计数暂存，交给下一条被接受的帧。累计淘汰数只计算本队列实际移除的帧，每帧计一次。终止清除的存量单独累计。已读帧交给消费者，队列无法撤回。
- `stats()` 包含当前帧数、分配字节数、有效音频时长、最老入队等待时长和累计接纳、读取、淘汰、拒绝、终止清除次数。等待时长取同一 `steady_clock`，媒体 PTS 保留在帧中。容量覆盖队列持有的媒体存储，队列元数据、正在处理的帧和调用方持有的存储由各层另计。

### 封口、取消与故障

| 操作 | 状态与唤醒语义 |
|---|---|
| `seal()` | 拒收新的提交并唤醒满队列生产者。读者继续取已接纳的帧，存量耗尽后读到可重复观察的 `EndOfStream`。 |
| `abort()` | 拒收新帧并丢弃队列存量，唤醒所有读写等待者。尚未提交的操作返回 `operation_aborted`。 |
| `fail(error)` | 保存首个故障，拒收、清空并唤醒未完成的操作。未观察到 EOS 时，等待中及后续 `read` 返回锁存的错误。错误运行路径禁止用正常 EOS 代替。 |
| `Operation` | 单次等待收到停止请求返回 `operation_aborted`，到绝对截止点返回 `deadline_exceeded`；操作取消或超时不修改队列状态。以临界区内的状态变更为提交点。已提交的入队或读取保留其成功结果。 |

控制状态位于媒体容器之外，满队列也可立即发出。`seal()` 可以在首个 EOS 被读到前升级为 `abort()` 或 `fail(error)`。`abort()`、`fail(error)` 或已观察到的 EOS 以最先发生的终止为准。读写处理等待时先观察已发生的终止状态，再检查该次操作的取消、截止时间和队列条件。封口时拒绝的写入返回 `invalid_state`。

输出适配器通过 `fail(error)` 上报已出队帧的发布错误。因为接纳回执可能已交给调用方，发布错误同时锁存于 `failure()`，即便队列已交付 EOS 仍可读取。输出端排空时先确认在途发布结束，再检查 `failure()`，发现故障即按共享错误合同返回。输入端已观察到 EOS 或队列已丢弃时，迟到的失败不会再终止另一条流。主动终止导致的预期取消不走发布故障路径。

## 5. 测试策略与验收

使用带序号的内存帧、可控生产者与消费者和 CTest。竞争用例通过闩锁或屏障固定先后，用过去的截止时间直接测超时。各测试带兜底超时用于发现死锁，通过条件由显式事件和结果决定。

| ID | 验收条件 |
|---|---|
| BUF-01 | 暂停读端，分别送入 10 个 20 ms PCM 帧和 10 个 I420 帧。音频读到 5–9，视频读到 8–9，首帧分别报告丢 5 和 8。将测试字节预算调低，用带填充的视频平面单独触发字节限制。将测试时长预算调低，用不同长度的音频帧单独触发时长限制。 |
| BUF-02 | 队列已满前后提交连空队列也放不下的帧，返回 `capacity_exceeded`。容量、存量内容、下一成功帧序号和淘汰计数维持原值。重复或回退的出口序号同样保留存量。 |
| BUF-03 | 填满 `wait` 队列后阻住生产者。读取释放空间后发生一次成功接纳。若先取消或过期，则保留旧帧并且该次提交未增加读取和接纳计数。 |
| BUF-04 | 满队列封口唤醒生产者，读者按序排空并两次读到 EOS。空队列阻塞的读者也被封口唤醒。封口、出队和丢弃竞争时，每个帧只会交付或被清除一次。 |
| BUF-05 | 故障与封口竞争，先封口但未读到 EOS 时，故障清空存量并向读写端传出同一份锁存错误。正常读取结束后模拟迟到的在途发布失败，`failure()` 可读，排空报告失败。 |
| BUF-06 | 用负载地址和移动语义验证接纳与读取沿途无需复制媒体字节。两条实时生产线程竞争时，交付顺序与已接纳序号一致，累计丢弃数与已接受帧实测相符。 |

## 6. 边界与审查状态

- 每次变更容量、所有权或唤醒逻辑，都运行全部 `media_buffer` 用例。新增依赖、改变丢弃策略或扩大跨队列一致性要求时，先更新规格。
- 模块只处理单队列。在途 I/O 的实际退出、跨媒体同步和多路调度由调用方负责。分布式缓冲、优先级队列、共享帧池和无锁实现留待后续需求。
- 审查参考了 GStreamer 的帧数、时间、字节和丢弃策略，以及 TEN 目标运行循环在积压时对数据与控制消息的不同处理。本规格的容量、状态与时钟约定由上述验收条件定义。[GStreamer 队列](https://gstreamer.freedesktop.org/documentation/coreelements/queue.html) · [TEN 入队检查](https://github.com/TEN-framework/ten-framework/blob/571ed3a73a543fe78371d3459260b9d9c0a64501/core/src/ten_runtime/engine/msg_interface/common.c#L305-L344)
