# io_uring 对比与误区

## 1. 同步和异步网络编程模型的区别

主要区别在于单次网络 IO 调用是否阻塞主线程，是否需要等待完成。

- `epoll`
  - 负责通知哪个 `fd` 有事件，即告诉你内核缓冲区有数据到达。
  - 然后用户空间负责调用 `accept`、`read`、`write` 等系统调用。
  - 这三个系统调用是同步的，会将内核缓冲区中的内容拷贝到用户态缓冲区。
  - 这种方式可扩展到 Reactor 模型。

- `io_uring`
  - 只需提前准备好 `accept`、`read`、`write`、`open` 等请求（支持 60 余种操作）。
  - 将请求一次性批量提交后，内核会根据操作码自动执行对应处理函数。
  - 例如提交 `read` 请求并传入用户态 buffer，等到获取对应 `cqe` 时，buffer 已经被内核填充。
  - 也就是说，拷贝到用户态的操作不需要我们同步阻塞主线程，而是由内核异步完成。
  - 完成后，内核会将结果推送到 `cq` 队列。
  - 这种模式属于调用后不用等待完成再返回，只需要 `submit`，可扩展到 Proactor 模型。

## 2. 默认模式与 `SOPoll` 模式的区别

### 默认模式

- 支持批量提交，将 N 个 IO 操作从 N 次系统调用降到 1 次 syscall。
- 通过 `peek_batch_cqe` 在用户态共享内存中读取 `tail`（一次内存屏障），获取所有已经完成的 `cqe`。
- 本质上大幅减少系统调用开销，性能得到提升。

### `SOPoll` 模式

- 内核会单独开启一个线程并绑定 CPU 核心。
- 该内核线程主动轮询对应的 `sq` 队列，发现 `sqe` 创建后立即执行。
- 执行过程与默认模式类似：若页缓存命中则直接返回，否则进入后台线程池处理。
- 后台线程池有两种工作模式：
  - 有数量限制的 worker，用于系统文件 IO；
  - 无数量限制的 worker，用于网络 IO。
- `SOPoll` 模式的性能更极致，因为省去了大部分系统调用。
- 缺点是非常消耗 CPU 核心，需要持续轮询；主线程也需不断 `peek_batch_cqe` 来实时获取内核完成的 IO。
- 适合场景：压力均衡、并发极高、对延迟非常敏感的环境。

## 3. `io_uring` 与零拷贝

### 常规读写

- `io_uring_prep_read` / `io_uring_prep_write` 仍然存在内核缓冲区 ↔ 用户缓冲区的数据拷贝。
- 这并非真正的零拷贝，拷贝次数与原生 `read` / `write` 相同。
- 区别在于前者异步不阻塞线程，后者同步阻塞线程。

### 真正零拷贝（需显式使用）

- Linux 5.8+ 提供专用操作：`IORING_OP_SEND_ZC` / `IORING_OP_RECV_ZC`。
- 网络收发时可省去用户态 → 内核态的拷贝，网卡直接通过 DMA 访问用户内存。
- 使用时需锁定内存页，属于扩展能力，并非默认行为。

### 误区说明

- 传言“`io_uring` 是零拷贝”属于简化说法。
- `io_uring` 只是原生支持零拷贝指令，并大幅减少系统调用与上下文切换开销。
- 常规用法并不等同于零拷贝特性。



## 4. 预注册缓冲区（provide_buffers + Buffer Select）

`Buffer Select` 和 `provide_buffers` 是 Linux `io_uring` 的原生高级特性，属于框架标准能力。

- 通过 `io_uring_prep_provide_buffers` 将预创建的缓冲区注册到 `io_uring`。
- 可以指定缓冲区数量、单个大小、分组号等。
- 后续 `recv/read` 请求可以无需自己提供用户缓冲区，由内核自动从注册缓冲组中分配空闲缓冲区。

示例：

```cpp
char bufs[BUFFERS_COUNT][MAX_MESSAGE_LEN] = {0};
io_uring_prep_provide_buffers(sqe, bufs, MAX_MESSAGE_LEN, BUFFERS_COUNT, group_id, 0);
io_uring_submit(&ring);
```

使用时：

```cpp
// 启用 Buffer Select，告诉内核不要使用 SQE 中指定的用户缓冲区。
// 因此此处传入 NULL，内核会从预注册的缓冲组中自动挑选一块 buffer。
io_uring_prep_recv(sqe, fd, NULL, message_size, 0);
io_uring_sqe_set_flags(sqe, IOSQE_BUFFER_SELECT);
// 指定本次读操作使用的缓冲区分组
sqe->buf_group = gid;
```

## 5. `io_uring_prep_send_zc` 实现真实零拷贝

### 接口作用

`io_uring_prep_send_zc` 是 `io_uring` 的发送零拷贝接口（Linux 5.8+）。

- 通常与预注册缓冲区（Buffer Select / Fixed Buffer）结合使用。
- 数据由网卡直接通过 DMA 从用户态缓冲区读取，绕过内核套接字缓冲区。
- 这样可以彻底减少 CPU 数据拷贝，显著提升吞吐。

### CQE 机制

一次 `SEND_ZC` SQE 可能会生成两个 CQE：

- 发送完成 CQE：表示系统调用本身已经完成，但硬件 DMA 可能还在访问内存，此时不能复用 buffer。
- 缓冲区释放 CQE：表示网卡已经使用完毕，buffer 可以安全回收复用。

内核会保证两者的顺序，无需额外的应用层串行约束。

### 手动链式方案（可选）

如果不想完全依赖内核自动通知，可以：

- 设置 `SEND_ZC_NO_COALESCE` 关闭自动合并能力；
- 在 `SEND_ZC` 之后追加 `NOP` 空操作 SQE；
- 将它们标记为 `IOSQE_IO_LINK`，强制串行执行；
- 在自定义 `NOP` 事件中处理 buffer 回收。

> 注意：如果保留内核自动通知，则不要额外添加链式通知，否则可能导致重复事件或逻辑异常。

## 6. 预注册缓冲区的好处

### 为什么普通 I/O 成本高？

每次普通用户态 I/O 可能都要执行：

- `get_user_pages()`：遍历页表并锁定物理页，防止被 swap 出；
- DMA 操作；
- `unpin_user_pages()`：解锁页面。

在高 IOPS 场景下（几十万 / 秒），这会带来巨大的开销，尤其是 TLB miss 和页表遍历非常昂贵。

### 预注册缓冲区有什么优势？

`Fixed Buffers` / `Buffer Select` 的思路是：

- 初始化时一次性将整个缓冲区批次 pin 住，内核建立永久映射；
- 后续 I/O 只按 buffer index 引用，不再反复走 `get_user_pages()` / `unpin_user_pages()`；
- 结果是：**在关键路径上完全去掉页锁定 / 解锁开销。**

### 与零拷贝扩展的关系

- 预注册并 pin 好的页面，天然可以直接给网卡 DMA 访问。
- `IORING_OP_SEND_ZC` 可以直接从你注册的页面发送数据，实现真正的网络零拷贝。
- 与普通 Buffer Select 相比，Fixed Buffer 需要应用层自己维护空闲池，但它更适合精细控制和零拷贝场景。


## 7. `readv` / `writev`：向量式 I/O

`readv` 和 `writev` 是一对向量式 I/O 系统调用，用于一次性读写多个不连续的缓冲区。

### 传统 `read` / `write` 的痛点

- `read(fd, buf, len)` / `write(fd, buf, len)` 只能操作一个连续内存块。
- 实际场景中经常遇到发送多段数据的需求，例如协议头 + 数据体 + 尾标。
- 如果使用普通 `write`，要么多次调用 `write`（多次系统调用，开销大），要么先把数据拷贝到一个大缓冲区中再发送（额外拷贝，开销大）。

`readv` / `writev` 的出现就是为了解决这个问题。

### `readv` / `writev` 核心概念

- `iov` 是一个 `struct iovec` 数组，每个元素代表一个独立缓冲区。
- `iovcnt` 表示数组中缓冲区的数量。

```c
#include <sys/uio.h>

ssize_t readv(int fd, const struct iovec *iov, int iovcnt);
ssize_t writev(int fd, const struct iovec *iov, int iovcnt);

struct iovec {
    void  *iov_base;  // 缓冲区起始地址
    size_t iov_len;   // 缓冲区长度
};
```

### `writev` 示例：发送多段数据

假设要发送：协议头 `header`、数据体 `body`、校验和 `checksum`。

传统写法：

```c
write(fd, &header, sizeof(header));
write(fd, body, body_len);
write(fd, &checksum, sizeof(checksum));
```

- 3 次系统调用
- 3 次用户态 / 内核态切换

使用 `writev`：

```c
struct iovec iov[3] = {
    {&header, sizeof(header)},
    {body, body_len},
    {&checksum, sizeof(checksum)}
};
writev(fd, iov, 3);
```

- 1 次系统调用
- 内核自动将三段数据拼接发送，无需额外拷贝

### `readv` 示例：接收数据到多个缓冲区

假设要接收一个协议包：先读 `header`，再读 `body`。

传统写法：

```c
read(fd, &header, sizeof(header));
read(fd, body, header.body_len);
```

- 2 次系统调用

使用 `readv`：

```c
struct iovec iov[2] = {
    {&header, sizeof(header)},
    {body, header.body_len}
};
readv(fd, iov, 2);
```

- 1 次系统调用
- 内核自动按顺序填充两个缓冲区

### 核心优势

- 减少系统调用次数：多段数据的读写从 N 次调用变成 1 次。
- 避免数据拷贝：无需先合并到一个大缓冲区再发送。
- 天然适合“协议头 + 数据体”场景。

### 在 `io_uring` 里的用法

`io_uring` 对 `readv` / `writev` 提供了专门支持，使用 `IORING_OP_READV` 和 `IORING_OP_WRITEV`。

```c
struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);

struct iovec iov[2] = {
    {buf1, len1},
    {buf2, len2}
};

io_uring_prep_writev(sqe, fd, iov, 2, 0);
```

`writev` / `readv` 在 `io_uring` 中同样可以显著减少系统调用次数，并保持对多个不连续缓冲区的高效支持。