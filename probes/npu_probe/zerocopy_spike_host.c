// Host prototype of the zero-copy bridge shape (042 phase B, step 1) — Linux-only protocol check.
//
// Validates the IPC mechanics the device spike needs, minus Android specifics (AHardwareBuffer
// allocation, QNN SHARED_BUFFER registration, SELinux): two slots are memfds whose fds travel once
// over AF_UNIX/SOCK_SEQPACKET via SCM_RIGHTS together with kick/done eventfds; per frame the parent
// writes the kick eventfd, the child (stub "daemon") copies in->out inside the shared slot and
// writes done. No payload bytes cross the socket after setup -- that is the property the 1080p
// arm needs (its dominant RTT term today is sender scheduling gaps on payload sends, 011-result).
//
// Build: cc -O2 -Wall -Wextra -o /tmp/zc_spike zerocopy_spike_host.c
// Exit 0 + "VERDICT=PASS" means: fd passing, eventfd doorbells, and slot ping-pong all work.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int xevfd(void) {
    int fd = eventfd(0, EFD_CLOEXEC);
    if (fd < 0) { perror("eventfd"); exit(1); }
    return fd;
}

static int xmemfd(const char* name, size_t bytes) {
    int fd = syscall(SYS_memfd_create, name, 0);
    if (fd < 0 || ftruncate(fd, (off_t)bytes)) { perror("memfd"); exit(1); }
    return fd;
}

static void send_fds(int sock, const int* fds, int n, const char* tag) {
    char buf[CMSG_SPACE(sizeof(int) * 8)];
    memset(buf, 0, sizeof(buf));
    struct iovec iov = { .iov_base = (void*)tag, .iov_len = 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = buf, .msg_controllen = sizeof(buf) };
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n);
    memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)n);
    msg.msg_controllen = c->cmsg_len;
    if (sendmsg(sock, &msg, 0) < 0) { perror("sendmsg"); exit(1); }
}

// Returns fds received; exits on short reads.
static int recv_fds(int sock, int* out, int max_out) {
    char buf[CMSG_SPACE(sizeof(int) * 8)];
    char byte = 0;
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = buf, .msg_controllen = sizeof(buf) };
    ssize_t r = recvmsg(sock, &msg, 0);
    if (r != 1) { perror("recvmsg"); exit(1); }
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
        fprintf(stderr, "no SCM_RIGHTS received\n");
        exit(1);
    }
    int n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
    if (n > max_out) n = max_out;
    memcpy(out, CMSG_DATA(c), sizeof(int) * (size_t)n);
    return n;
}

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void wait_evfd(int fd) {
    uint64_t v = 0;
    ssize_t r = read(fd, &v, sizeof(v));  // eventfd counters drain on read
    if (r != (ssize_t)sizeof(v)) { perror("eventfd read"); exit(1); }
}

static void kick_evfd(int fd, uint64_t v) {
    if (write(fd, &v, sizeof(v)) != (ssize_t)sizeof(v)) { perror("eventfd write"); exit(1); }
}

enum { SLOT_BYTES = 1 << 20, IN_OFF = 0, OUT_OFF = 1 << 19, PAYLOAD = 4096, ITERS = 2000 };

int main(void) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) { perror("socketpair"); return 1; }
    pid_t pid = fork();
    if (pid == 0) {  // stub daemon
        close(sv[0]);
        int fds[4];
        int n = recv_fds(sv[1], fds, 4);  // slot0 slot1 kick done
        if (n != 4) { fprintf(stderr, "daemon: got %d fds\n", n); _exit(2); }
        char* slot[2];
        for (int i = 0; i < 2; ++i) {
            slot[i] = mmap(nullptr, SLOT_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
            if (slot[i] == MAP_FAILED) { perror("mmap slot"); _exit(2); }
        }
        for (int it = 0; it < ITERS; ++it) {
            wait_evfd(fds[2]);  // kick value packs the slot index in low bits
            int s = it & 1;
            memcpy(slot[s] + OUT_OFF, slot[s] + IN_OFF, PAYLOAD);  // stub execute: in -> out
            kick_evfd(fds[3], 1);
            char ack = 'a';
            if (send(sv[1], &ack, 1, 0) != 1) _exit(2);
        }
        _exit(0);
    }
    close(sv[1]);
    int slot_fd[2];
    for (int i = 0; i < 2; ++i) {
        slot_fd[i] = xmemfd(i ? "slot1" : "slot0", SLOT_BYTES);
    }
    int kick = xevfd(), done = xevfd();
    int setup[4] = { slot_fd[0], slot_fd[1], kick, done };
    send_fds(sv[0], setup, 4, "S");
    // Parent keeps its own mappings of the slots (the "GPU writes in place" analogue).
    char* slot[2];
    for (int i = 0; i < 2; ++i) {
        slot[i] = mmap(nullptr, SLOT_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, slot_fd[i], 0);
        if (slot[i] == MAP_FAILED) { perror("mmap parent slot"); return 1; }
    }
    double total = 0, worst = 0;
    for (int it = 0; it < ITERS; ++it) {
        int s = it & 1;
        for (int i = 0; i < PAYLOAD; ++i) slot[s][IN_OFF + i] = (char)(it + i);
        uint64_t t0 = now_us();
        kick_evfd(kick, 1);
        wait_evfd(done);
        char ack = 0;
        if (recv(sv[0], &ack, 1, 0) != 1) { fprintf(stderr, "missing ack\n"); return 1; }
        double dt = (double)(now_us() - t0);
        total += dt;
        if (dt > worst) worst = dt;
        for (int i = 0; i < PAYLOAD; ++i) {
            if (slot[s][OUT_OFF + i] != (char)(it + i)) {
                fprintf(stderr, "data mismatch iter %d byte %d\n", it, i);
                return 1;
            }
        }
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "daemon stub failed: status=%d\n", status);
        return 1;
    }
    printf("zerocopy spike host: %d iters, avg %.2f us, worst %.2f us (ping-pong, payload %d B)\n",
           ITERS, total / ITERS, worst, PAYLOAD);
    printf("VERDICT=PASS (fd passing + eventfd doorbells + shared-slot ping-pong work)\n");
    return 0;
}
