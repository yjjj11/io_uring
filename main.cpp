#include "server.h"
#include <cstdio>
#include <cstring>
#include <signal.h>

// ===================== 业务实现：Echo 服务 =====================
class EchoHandler : public IConnectionHandler {
public:
    void OnConnect(int fd) override {
        printf("[Echo] Client connected, fd = %d\n", fd);
    }

    void OnMessage(int fd, const char* data, size_t len) override {
        printf("[Echo] Recv %zu bytes from fd %d: %.*s\n", len, fd, (int)len, data);
        // 注意：data 指向内核 fixed buffer，异步处理必须深拷贝
    }

    void OnDisconnect(int fd) override {
        printf("[Echo] Client disconnected, fd = %d\n", fd);
    }
};

int main(int argc, char* argv[]) {
    int port = 8080;
    if (argc > 1) {
        port = atoi(argv[1]);
    }

    EchoHandler echo_handler;
    ServerConfig cfg;
    cfg.port             = port;
    cfg.backlog          = 512;
    cfg.worker_threads   = 4;
    cfg.max_connections  = 4096;
    cfg.max_message_len  = 2048;

    UringServer server(&echo_handler, cfg);

    // 优雅关闭：用 sigwait 等待 SIGINT/SIGTERM
    // 先阻塞信号，避免默认行为（终止进程）
    sigset_t sig_mask;
    sigemptyset(&sig_mask);
    sigaddset(&sig_mask, SIGINT);
    sigaddset(&sig_mask, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sig_mask, nullptr);

    if (!server.Start()) {
        fprintf(stderr, "Server start failed\n");
        return 1;
    }

    // 主线程阻塞等待退出信号
    int signo = 0;
    sigwait(&sig_mask, &signo);
    printf("Received signal %d (%s), shutting down...\n",
           signo, signo == SIGINT ? "SIGINT" : "SIGTERM");

    server.Stop();
    printf("Server exited cleanly.\n");
    return 0;
}
