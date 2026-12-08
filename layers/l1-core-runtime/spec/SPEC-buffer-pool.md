# L1 Core Runtime · 定长字节块池

`BufferPool` 在构造时分配固定数量的字节块，供跨线程交接二进制数据。L3 的 `AudioFrame` 和 `VideoFrame` 继续负责样本、平面、格式与时间戳。公开头文件为 `core_runtime/buffer_pool.hpp`，命名空间为 `meili::runtime`，链接目标为 `core_runtime`。

## 接口与所有权

| 接口 | 可观察行为 |
|---|---|
| `BufferPool(block_size, block_count)` | 两个参数以字节数和块数计，均须大于零。零值抛出 `std::invalid_argument`，按指针粒度向上取整后的单块或总空间超过 `PTRDIFF_MAX` 时抛出 `std::length_error`。分配失败时传播分配器异常。 |
| `try_acquire()` | 线程安全。返回 `std::optional<BufferLease>`。池耗尽时立即返回空值。成功时整块已清零，有效负载可使用恰好 `block_size` 个字节。 |
| `BufferLease::bytes()` | 返回 `std::span<std::byte>`，常量租约返回只读视图。移动保留块地址与内容，源租约的视图变为空。视图的有效期截止于该块归还时。 |
| 移动赋值与析构 | 覆盖已有租约时，先将旧块归还其原池。租约析构可发生在任何线程。每个活跃租约独占一块，最后一个在外租约可以晚于池对象销毁。 |

池由 Boost.Pool 的 `simple_segregated_storage` 管理空闲块。内部步长为大于等于 `block_size` 的最小 `sizeof(void*)` 倍数，块的起始地址满足指针对齐要求。存储区共占 `stride × block_count` 字节，空闲块复用自身空间存放链表指针。获取与归还复用该存储区，竞争时可能短暂等待互斥锁。清零在锁外执行，工作量正比于块大小。池与最后一份租约均释放时，底层存储一并释放。销毁池对象前须结束对该对象的获取调用。跨线程传递同一租约或读写其字节时，调用方负责同步。

## 本地验收

| 编号 | GoogleTest 用例 | 验收行为 |
|---|---|---|
| MEM-01 | `rejects_invalid_dimensions_before_allocation`、`tiny_and_odd_blocks_keep_exact_extent_and_aligned_independent_slots` | 拒绝零维度和对齐取整、乘法超限。核对 1、3、9、17 字节块的可写长度、对齐与相互独立。 |
| MEM-02 | `leases_distinct_blocks_and_reuses_only_returned_storage` | 获取两个块后池耗尽，归还一个后只有它可被重新获取，原地址复用，先前内容清零，另一块内容完整。 |
| MEM-03 | `move_assignment_returns_old_slot_to_its_own_pool_once` | 两个容量为一的池之间移动租约，核对各自归还次数、原地址和数据。 |
| MEM-04 | `moved_lease_outlives_pool_and_retains_bytes_on_another_thread` | 池销毁后将租约移交工作线程，逐字节检查数据，包括零字节。 |
| MEM-05 | `contending_threads_share_a_fixed_capacity` | 六线程竞争两个槽位，分别写入标记，另一组线程归还。随后只能重新获取两个块。 |

LiveKit C++ 单测验证修改一帧后另一帧的数据独立，并在移动后检查数据大小。MEM-02 和 MEM-03 对两个在用字节块分别写入标记，再检查移动及复用的结果。[LiveKit AudioFrame 单测](https://github.com/livekit/client-sdk-cpp/blob/79d53cee75ca4e8d0ea9a8c8665ae354279474d3/src/tests/unit/test_audio_frame.cpp#L130-L157)

VideoSDK C++ β6 的公开接口注明帧回调的借用期限。其 Python RTC 依赖 vsaiortc 的音频缓冲测试为不同包写入不同字节并检查实际交付的内容。MEM-04 和 MEM-05 将这种检查用于租约的跨线程交接。所参考的 VideoSDK 测试来自该 Python 依赖。[VideoSDK C++ 借用契约](https://github.com/videosdk-live/videosdk-rtc-cpp-sdk/blob/a864e17f0b8a98d41c45d21f1eecc548edd18d36/include/videosdk/Meeting.hpp#L167-L192) · [vsaiortc 单测](https://github.com/zujonow/vs-aiortc/blob/5d6a512f6b2b1a1b05e38e8f2468717753f45fc0/tests/test_jitterbuffer.py#L221-L259)
