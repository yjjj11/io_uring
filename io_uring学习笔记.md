# io_uring 学习笔记

---

## Q：SSD 没有机械臂了，为什么仍追求顺序写？

**A：闪存的物理限制仍在，三个原因：**

1. **闪存像笔记本**——单页可写，改一页却要重写整个大区块（擦除单位 >> 写入单位），随机写触发"写放大"，多出巨量无效工作。

2. **高速缓存像草稿纸**——零散小数据很快占满 DRAM 缓存，被迫频繁刷盘降速。

3. **FTL 控制器像分拣员**——地址杂乱没法批量处理，GC 时还要搬运更多有效页，效率变低。

> 顺序写对 SSD 的意义和机械硬盘时代一样重要，只是原因从"寻道延迟"变成了"写放大 + 缓存碎片 + GC 开销"。

---

## io_uring API 参考（Echo Server 实战总结）

### 一、初始化与销毁

| API | 作用 |
|-----|------|
| `io_uring_queue_init` | 在内核创建 SQ + CQ 两个环形队列，通过 mmap 映射到用户空间 |
| `io_uring_queue_exit` | 销毁 io_uring 实例，释放 mmap 映射和内核资源 |

```cpp
struct io_uring ring;
io_uring_queue_init(RING_QUEUE_SIZE, &ring, 0);   // flags=0 普通模式
io_uring_queue_exit(&ring);
```

**flags 常用值：**
- `0`：普通模式，每次提交 SQE 都需要 `io_uring_enter` 系统调用通知内核
- `IORING_SETUP_SQPOLL`：内核线程自动轮询 SQ 环，用户态写共享内存即完成提交，**零系统调用提交路径**

---

### 二、准备 SQE（提交任务）

所有 `io_uring_prep_*` 函数只操作**共享内存**，不触发系统调用。

#### `io_uring_get_sqe` —— 获取一个空闲的 SQE 槽位

```cpp
struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
if (!sqe) return;  // SQ 环满了，需要先 submit 腾空
```

#### `io_uring_prep_accept` —— 准备 accept 任务

```cpp
io_uring_prep_accept(sqe, listenFd, addr, addrlen, flags);
// 参数同 accept(2)，flags 同 accept4(2) 的 SOCK_NONBLOCK | SOCK_CLOEXEC
```

#### `io_uring_prep_read` —— 准备读任务

```cpp
io_uring_prep_read(sqe, fd, buf, len, offset);
// offset：文件偏移量；对 socket 无效（传 0）
```

#### `io_uring_prep_write` —— 准备写任务

```cpp
io_uring_prep_write(sqe, fd, buf, len, offset);
// offset：文件偏移量；对 socket 无效（传 0）
```

> **关键理解：** read/write 的 offset 是**文件偏移**，不是 buffer 偏移。
> 对 socket 永远传 0（被忽略）。想从 buffer 中间开始读写，传 `buf + n` 给 prep 函数。

#### `io_uring_sqe_set_data` —— 设置 SQE 的 user_data（用于 CQE 回来时区分任务）

```cpp
io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(fd));
// CQE 回来时 cqe->user_data 就是 fd
```

**区分读/写完成的编码技巧：**
```cpp
static constexpr uint64_t WRITE_FLAG = 1ULL << 31;

// 读事件用 fd
io_uring_sqe_set_data(sqe, (void*)(uint64_t)fd);

// 写事件用 fd | WRITE_FLAG  （最高位标记为写）
io_uring_sqe_set_data(sqe, (void*)(uint64_t)(fd | WRITE_FLAG));

// CQE 处理时检查：
bool isWrite = userData & WRITE_FLAG;
int realFd = userData & ~WRITE_FLAG;
```

---

### 三、提交 SQE 到内核

| API | 系统调用次数 | 行为 |
|-----|:-:|------|
| `io_uring_submit` | 1 | 将 SQ 环中所有待处理的 SQE 刷给内核，**不等完成就返回** |
| `io_uring_submit_and_wait` | 1 | 提交 SQE + 阻塞等待至少 N 个 CQE 完成 |
| `io_uring_submit_and_wait_timeout` | 1 | 同上，但带超时 |

```cpp
io_uring_submit(&ring);                    // 提交就走
io_uring_submit_and_wait(&ring, 1);        // 提交 + 等至少 1 个完成
```

**说明：** `io_uring_submit` 内部调用了 `io_uring_enter` 系统调用，但仅用于"通知内核消费 SQ 环"。如果用了 `IORING_SETUP_SQPOLL`，内核线程会自动轮询 SQ，连这个 syscall 都不需要。

---

### 四、收割 CQE（获取完成结果）

#### 阻塞式

| API | 作用 |
|-----|------|
| `io_uring_wait_cqe` | 阻塞直到有 CQE 可用，返回一个 CQE |
| `io_uring_wait_cqe_nr` | 阻塞直到有 N 个 CQE 可用 |
| `io_uring_wait_cqe_timeout` | 带超时的阻塞等待 |

```cpp
struct io_uring_cqe *cqe;
io_uring_wait_cqe(&ring, &cqe);        // 等一个
// 处理完后一定要告诉内核已消费：
io_uring_cqe_seen(&ring, cqe);         // 标记 1 个已消费
```

#### 非阻塞式（业界主流）

| API | 作用 |
|-----|------|
| `io_uring_peek_cqe` | 有 CQE 返回 0 并取出一个，没有返回 `-EAGAIN` |
| `io_uring_peek_batch_cqe` | 一次内存屏障，批量取出所有可用 CQE 指针到数组，返回个数 |
| `io_uring_for_each_cqe` | 宏，遍历所有可用 CQE，内部每次循环都读一次 ktail |

```cpp
// peek_batch：一次 barrier，批量取
struct io_uring_cqe *batch[32];
unsigned count = io_uring_peek_batch_cqe(&ring, batch, 32);
for (unsigned i = 0; i < count; i++) {
    handle(batch[i]);
}
io_uring_cq_advance(&ring, count);     // 批量标记已消费

// for_each_cqe：宏，每次循环读一次 ktail（acquire 屏障）
struct io_uring_cqe *cqe;
unsigned head, count = 0;
io_uring_for_each_cqe(&ring, head, cqe) {
    handle(cqe);
    count++;
}
io_uring_cq_advance(&ring, count);
```

#### 标记消费

| API | 作用 |
|-----|------|
| `io_uring_cqe_seen` | 标记 **1 个** CQE 已消费，释放槽位 |
| `io_uring_cq_advance` | 标记 **N 个** CQE 已消费，批量释放槽位 |

```cpp
io_uring_cqe_seen(&ring, cqe);         // 标记 1 个
io_uring_cq_advance(&ring, count);     // 标记 count 个（推荐）
```

> `io_uring_cq_advance` 的实现就是写共享内存的 `khead` 指针：
> ```c
> *cq->khead = *cq->khead + nr;   // 纯用户态操作，无 syscall
> ```

---

### 五、API 对比总结

#### 提交方式对比

| 方式 | syscall/轮 | 阻塞？ | 适用场景 |
|------|:-:|:-:|------|
| `submit` | 1 | 否 | 异步主循环，提交后去做其他事 |
| `submit_and_wait` | 1 | 是（等事件） | **业界主流**，类似 epoll_wait，等事件 + 批量处理 |
| `SQPOLL + submit` | 0 | 否 | 极致性能，高吞吐场景 |

#### 收割方式对比

| 方式 | acquire 屏障 | 使用方式 | 适用场景 |
|------|:-:|------|------|
| `for_each_cqe` | 每次循环 1 次 | 宏，直接迭代 CQ 环 | CQE 少（1～3 个），代码简洁 |
| `peek_batch_cqe` | 总共产 1 次 | 先批量取到数组，再遍历数组 | **CQE 多时更高效**，需要额外数组 |
| `wait_cqe` | 1 + syscall | 阻塞等一个 | 配合 submit 分步用的旧模式 |

#### 阻塞 vs 非阻塞

```
❌ 同步阻塞：read() → 等 → 处理 → read() → 等 → 处理
   每步都等"这一次"IO 完成，线程卡死

✅ submit_and_wait（业界主流）：
   submit + wait → 一次收割 N 个 CQE → submit + wait → ...
   等的是"任意一个"事件，醒来批量处理
   类似 epoll_wait，这是标准事件循环

✅ 纯异步：
   submit(不等) → 非阻塞收割 → 没事件就去干别的 → 再回来看
   适合和其他事件源（epoll、定时器）整合，更灵活
```

---

### 六、SMP 内存模型说明

io_uring 的 SQ 和 CQ 环是内核与用户态**共享内存**的，多核环境下需要内存屏障保证可见性：

- **`io_uring_smp_load_acquire`**：读端屏障，保证后续读操作看到的是最新写入的值。`for_each_cqe` 每次迭代都调用它来读 ktail。
- **`io_uring_smp_store_release`**：写端屏障，保证之前的写操作对读端可见。`cq_advance` 内部用它写 khead。

这就是 `peek_batch_cqe` 比 `for_each_cqe` 快的原因 —— 少了很多次 acquire 屏障。

---

### 七、Echo Server 常见陷阱

1. **写完成误判为读完成**：读和写的 user_data 必须区分，否则写完成后 `ret > 0` 会触发另一轮写导致死循环。
2. **Buffer 覆盖**：`PrepareWrite` 和 `PrepareRead` 用同一个 buf，如果 read 在 write 之前完成会覆盖数据。io_uring 默认按 SQE 提交顺序处理，write 先提交所以先完成。
3. **TCP 流式特性**：read 一次不一定读完"一条消息"，echo 恰好不需要消息边界才省心。
4. **部分写**：write 可能只写了部分字节（`ret < len`），严谨处理需补写剩余部分。
