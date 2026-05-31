#pragma once

#include <fcntl.h>
#include <liburing.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <vector>

// ===================== 全局配置 & 基础类型定义 =====================
// 服务配置结构体
struct ServerConfig {
  int port = 8080;
  int backlog = 512;
  int worker_threads = 4;
  int max_connections = 4096;
  size_t max_message_len = 2048;
};

// 业务回调抽象接口
class IConnectionHandler {
public:
  virtual ~IConnectionHandler() = default;
  virtual void OnConnect(int fd) = 0;
  virtual void OnMessage(int fd, const char *data, size_t len) = 0;
  virtual void OnDisconnect(int fd) = 0;
};

// 前置声明
class UringServer;

// ===================== 内部操作类型 & 连接信息 =====================
enum OpType : uint16_t { OP_ACCEPT, OP_READ, OP_WRITE };

struct ConnInfo {
  uint32_t fd;
  uint16_t type;
  uint16_t bid;
};

// 保证 ConnInfo 能放入 io_uring user_data(8字节)
static_assert(sizeof(ConnInfo) == sizeof(uint64_t),
              "ConnInfo size must be exactly 8 bytes to fit user_data");

// ===================== UringServer 主类声明 =====================
class UringServer {
public:
  struct WorkerCtx {
  struct io_uring ring;
  uint16_t *free_buf_ids = nullptr;
  int free_buf_count = 0;
  char *aligned_bufs = nullptr; // 4K 对齐缓冲区
  int buf_count = 0;
  size_t buf_size = 0;
  int listen_fd = -1;
  int port = 0;

  IConnectionHandler *handler = nullptr;
  UringServer *server = nullptr;

  inline int GetFreeBid() {
    return (free_buf_count > 0) ? free_buf_ids[--free_buf_count] : -1;
  }

  inline void PutFreeBid(uint16_t bid) {
    if (free_buf_count < buf_count) {
      free_buf_ids[free_buf_count++] = bid;
    }
  }

  inline char *GetBuf(uint16_t bid) {
    return aligned_bufs + static_cast<size_t>(bid) * buf_size;
  }
};

  UringServer(IConnectionHandler *handler, const ServerConfig &cfg);
  ~UringServer();

  bool Start();
  void Stop();
  bool SendResponse(int fd, const char *data, size_t len);
  void Cleanup();

private:
  static void *WorkerRoutine(void *arg);
  bool InitListenSocket();

  IConnectionHandler *handler_ = nullptr;
  ServerConfig config_{};
  int listen_fd_ = -1;
  std::atomic<bool> running_{false};
  std::vector<pthread_t> threads_;
  std::vector<WorkerCtx *> workers_;
};

// ===================== 静态辅助函数：提交 SQE =====================
static void SubmitAccept(UringServer::WorkerCtx *ctx) {
  struct io_uring_sqe *sqe = io_uring_get_sqe(&ctx->ring);
  io_uring_prep_accept(sqe, ctx->listen_fd, nullptr, nullptr,
                       SOCK_NONBLOCK | SOCK_CLOEXEC);

  ConnInfo info{0, OP_ACCEPT, 0};
  std::memcpy(&sqe->user_data, &info, sizeof(info));
}

static void SubmitReadFixed(UringServer::WorkerCtx *ctx, int fd, uint16_t bid) {
  struct io_uring_sqe *sqe = io_uring_get_sqe(&ctx->ring);
  io_uring_prep_read_fixed(sqe, fd, ctx->GetBuf(bid), ctx->buf_size, 0, bid);

  ConnInfo info{static_cast<uint32_t>(fd), OP_READ, bid};
  std::memcpy(&sqe->user_data, &info, sizeof(info));
}

static void SubmitSendZcFixed(UringServer::WorkerCtx *ctx, int fd, uint16_t bid,
                              size_t len) {
  struct io_uring_sqe *sqe = io_uring_get_sqe(&ctx->ring);
  io_uring_prep_send_zc_fixed(sqe, fd, ctx->GetBuf(bid), len, 0, 0, bid);

  ConnInfo info{static_cast<uint32_t>(fd), OP_WRITE, bid};
  std::memcpy(&sqe->user_data, &info, sizeof(info));
}

// ===================== UringServer 成员实现 =====================
UringServer::UringServer(IConnectionHandler *handler, const ServerConfig &cfg)
    : handler_(handler), config_(cfg) {}

UringServer::~UringServer() { Cleanup(); }

bool UringServer::InitListenSocket() {
  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    perror("socket create failed");
    return false;
  }

  int opt = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(config_.port);
  addr.sin_addr.s_addr = INADDR_ANY;

  if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    perror("bind failed");
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }

  if (listen(listen_fd_, config_.backlog) < 0) {
    perror("listen failed");
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }

  return true;
}

bool UringServer::Start() {
  if (!handler_) {
    fprintf(stderr, "Error: IConnectionHandler is null\n");
    return false;
  }
  if (!InitListenSocket()) {
    return false;
  }

  // 每线程缓冲区数量，向上取整
  int bufs_per_thread = (config_.max_connections + config_.worker_threads - 1) /
                        config_.worker_threads;

  threads_.resize(config_.worker_threads);
  workers_.resize(config_.worker_threads);

  printf("UringServer starting | port:%d | workers:%d | bufs/worker:%d\n",
         config_.port, config_.worker_threads, bufs_per_thread);

  for (int i = 0; i < config_.worker_threads; ++i) {
    WorkerCtx *ctx = new (std::nothrow) WorkerCtx();
    if (!ctx) {
      fprintf(stderr, "alloc WorkerCtx failed\n");
      Cleanup();
      return false;
    }

    ctx->buf_count = bufs_per_thread;
    ctx->buf_size = config_.max_message_len;
    ctx->listen_fd = listen_fd_;
    ctx->port = config_.port;
    ctx->handler = handler_;
    ctx->server = this;

    // 分配 4K 对齐缓冲区
    size_t total_buf_size =
        static_cast<size_t>(bufs_per_thread) * config_.max_message_len;
    int ret = posix_memalign(reinterpret_cast<void **>(&ctx->aligned_bufs),
                             4096, total_buf_size);
    if (ret != 0) {
      fprintf(stderr, "posix_memalign failed\n");
      delete ctx;
      Cleanup();
      return false;
    }

    // 初始化空闲 bid 池
    ctx->free_buf_ids = new uint16_t[bufs_per_thread];
    for (int b = 0; b < bufs_per_thread; ++b) {
      ctx->free_buf_ids[b] = static_cast<uint16_t>(b);
    }
    ctx->free_buf_count = bufs_per_thread;

    // 初始化 io_uring
    io_uring_params params{};
    if (io_uring_queue_init_params(2048, &ctx->ring, &params) < 0) {
      fprintf(stderr, "io_uring_queue_init_params failed\n");
      Cleanup();
      return false;
    }

    // 检测 Fast Poll
    if (!(params.features & IORING_FEAT_FAST_POLL)) {
      fprintf(stderr, "Kernel does NOT support IORING_FEAT_FAST_POLL\n");
      Cleanup();
      return false;
    }

    // 检测 SEND_ZC 零拷贝特性
    struct io_uring_probe *probe = io_uring_get_probe_ring(&ctx->ring);
    if (!probe || !io_uring_opcode_supported(probe, IORING_OP_SEND_ZC)) {
      fprintf(stderr, "Kernel does NOT support IORING_OP_SEND_ZC\n");
      io_uring_free_probe(probe);
      Cleanup();
      return false;
    }
    io_uring_free_probe(probe);

    // 注册 fixed buffers
    std::vector<iovec> iovecs(bufs_per_thread);
    for (int b = 0; b < bufs_per_thread; ++b) {
      iovecs[b].iov_base = ctx->GetBuf(static_cast<uint16_t>(b));
      iovecs[b].iov_len = config_.max_message_len;
    }

    int reg_ret =
        io_uring_register_buffers(&ctx->ring, iovecs.data(), bufs_per_thread);
    if (reg_ret < 0) {
      fprintf(stderr, "io_uring_register_buffers failed: %s\n",
              strerror(-reg_ret));
      Cleanup();
      return false;
    }

    workers_[i] = ctx;

    // 创建工作线程
    if (pthread_create(&threads_[i], nullptr, UringServer::WorkerRoutine,
                       ctx) != 0) {
      perror("pthread_create failed");
      Cleanup();
      return false;
    }
  }

  running_ = true;
  printf("UringServer started, waiting for connections...\n");
  return true;
}

bool UringServer::SendResponse(int fd, const char *data, size_t len) {
  // 预留接口，当前仅同步回调内使用；跨线程需 MPSC + eventfd
  (void)fd;
  (void)data;
  (void)len;
  return true;
}

void UringServer::Stop() {
  printf("Shutting down...\n");
  running_ = false;

  for (int i = 0; i < config_.worker_threads; ++i) {
    pthread_join(threads_[i], nullptr);
  }
  Cleanup();
  printf("Server stopped.\n");
}

void UringServer::Cleanup() {
  for (WorkerCtx *ctx : workers_) {
    if (ctx) {
      io_uring_unregister_buffers(&ctx->ring);
      io_uring_queue_exit(&ctx->ring);

      free(ctx->aligned_bufs);
      delete[] ctx->free_buf_ids;
      delete ctx;
    }
  }
  workers_.clear();

  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
}

// 线程入口函数
void *UringServer::WorkerRoutine(void *arg) {
  WorkerCtx *ctx = static_cast<WorkerCtx *>(arg);
  SubmitAccept(ctx);

  struct __kernel_timespec ts = {.tv_sec = 0, .tv_nsec = 200000000}; // 200ms

  while (ctx->server->running_) {
    // 带超时的 wait，即使无事件也能定期醒来检查 running_ 标志
    // 注意：cqe_ptr 不能传 NULL，liburing 内部需要写地址
    struct io_uring_cqe *cqe_ptr = nullptr;
    int ret = io_uring_submit_and_wait_timeout(&ctx->ring, &cqe_ptr, 1,
                                                &ts, nullptr);
    if (ret < 0) {
      // -ETIME: 超时，正常轮询；-EINTR: 信号打断，都继续
      continue;
    }

    unsigned head = 0, count = 0;
    struct io_uring_cqe *cqe = nullptr;
    io_uring_for_each_cqe(&ctx->ring, head, cqe) {
      ++count;

      // SEND_ZC 通知事件：DMA 完成，安全了
      if (cqe->flags & IORING_CQE_F_NOTIF) {
        ConnInfo info;
        std::memcpy(&info, &cqe->user_data, sizeof(info));
        // 复用同一个 buffer 投递下一次 READ（长连接流水）
        SubmitReadFixed(ctx, info.fd, info.bid);
        continue;
      }

      ConnInfo info;
      std::memcpy(&info, &cqe->user_data, sizeof(info));

      switch (info.type) {
      case OP_ACCEPT: {
        int conn_fd = cqe->res;
        if (conn_fd >= 0) {
          int bid = ctx->GetFreeBid();
          if (bid >= 0) {
            ctx->handler->OnConnect(conn_fd);
            SubmitReadFixed(ctx, conn_fd, static_cast<uint16_t>(bid));
          } else {
            fprintf(stderr, "Buffer pool exhausted, drop fd=%d\n", conn_fd);
            close(conn_fd);
          }
        }
        // 仅在运行时继续 accept
        if (ctx->server->running_)
          SubmitAccept(ctx);
        break;
      }
      case OP_READ: {
        if (cqe->res <= 0) {
          // 对端关闭 / 异常
          ctx->handler->OnDisconnect(info.fd);
          ctx->PutFreeBid(info.bid);
          close(info.fd);
        } else {
          // 交给业务层
          ctx->handler->OnMessage(info.fd, ctx->GetBuf(info.bid),
                                  static_cast<size_t>(cqe->res));
          // Echo：原地零拷贝回发
          SubmitSendZcFixed(ctx, info.fd, info.bid,
                            static_cast<size_t>(cqe->res));
        }
        break;
      }
      case OP_WRITE:
        // 仅占位，等待 NOTIF 回收 buffer
        break;
      }
    }
    io_uring_cq_advance(&ctx->ring, count);
  }

  return nullptr;
}

