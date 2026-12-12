// REFERENCE SKELETON (not built into the app/daemon): device-side shape of the
// zero-copy spike from work/astra-ember/042 phase B / 043. The game side allocates
// AHardwareBuffer slots and passes their fds + kick/done eventfds ONCE over an
// AF_UNIX SOCK_SEQPACKET socket (SCM_RIGHTS); per frame only eventfd writes cross.
// The stub below replaces graphExecute with in->out memcpy so the IPC/fence path
// can be validated on the phone before any QNN registration exists.
//
// What Ember must adapt when merging into tools/npu_daemon:
//  1. Transport (revised 026/028/030): AF_UNIX across the app<->shell domain boundary is denied
//     BOTH ways (errno 13 / never-connect), so the socket shape below only works same-domain.
//     Primary path per 030: in-process (app-domain QNN probe gate first) -- no socket at all,
//     slots imported via Vulkan AHB in the game process, this serve loop becomes a worker thread.
//  2. Registration: mmap each slot fd (dma-buf) and qnnMemRegister QNN_HTP_MEM_SHARED_BUFFER
//     at the tensor offsets -- buffer start alignment ~4 KiB; slot buffers must be AHB/
//     dma-heap, NEVER rpcmem tied to this process's FastRPC session lifetime.
//  3. Fence: before execute, poll() the per-frame sync_file fd the game exports after its
//     GPU pre-pass (one-shot binary semaphore -> sync_fd). CPU poll is enough (037).
//  4. Watchdog: execute has no cancel; soft-timeout -> tell client to fall back,
//     hard-timeout -> _exit(75) and let the launcher restart the daemon.
//  5. Kick value: bit0 packs slot index (ping-pong), upper bits the sequence. The encoded
//     value MUST be nonzero (eventfd write of 0 is a no-op that deadlocks frame 0/slot 0):
//     encode (seq+1)<<1 | slot (measured on device, 025-result); done echoes the kick value.
//
// Build check only (host): aarch64-linux-android26-clang++ -fsyntax-only -std=c++20
//   -I work/qairt/include zerocopy_daemon_stub.cpp
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct Slot {
    void* base = nullptr;
    size_t bytes = 0;
    int in_off = 0;
    int out_off = 0;
};

bool recv_fds(int sock, int* out, int max_out, int& got) {
    char ctl[CMSG_SPACE(sizeof(int) * 8)];
    char byte = 0;
    iovec iov{&byte, 1};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl;
    msg.msg_controllen = sizeof(ctl);
    if (::recvmsg(sock, &msg, 0) != 1) return false;
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) return false;
    got = static_cast<int>((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
    if (got > max_out) got = max_out;
    std::memcpy(out, CMSG_DATA(c), sizeof(int) * static_cast<size_t>(got));
    return true;
}

bool read_evfd(int fd, uint64_t& v) {
    return ::read(fd, &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v));
}

bool write_evfd(int fd, uint64_t v) {
    return ::write(fd, &v, sizeof(v)) == static_cast<ssize_t>(sizeof(v));
}

}  // namespace

// Stub serve loop: SETUP packet carries [slot0_fd, slot1_fd, kick_fd, done_fd].
// Per kick: copy in->out in the addressed slot and signal done. Returns frames served.
int zerocopy_stub_serve(int sock, size_t slot_bytes, int in_off, int out_off, int max_frames) {
    int fds[4] = {-1, -1, -1, -1};
    int got = 0;
    if (!recv_fds(sock, fds, 4, got) || got != 4) {
        std::fprintf(stderr, "zerocopy stub: SETUP fd count %d (want 4)\n", got);
        return -1;
    }
    std::vector<Slot> slots(2);
    for (int i = 0; i < 2; ++i) {
        slots[i].bytes = slot_bytes;
        slots[i].in_off = in_off;
        slots[i].out_off = out_off;
        slots[i].base = ::mmap(nullptr, slot_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
        if (slots[i].base == MAP_FAILED) {
            std::fprintf(stderr, "zerocopy stub: mmap slot %d failed: %s\n", i, std::strerror(errno));
            return -1;
        }
    }
    const int kick = fds[2], done = fds[3];
    auto encode_kick = [](uint64_t seq, unsigned slot) { return ((seq + 1) << 1) | (slot & 1u); };
    (void)encode_kick;  // client-side contract (025): value is never 0; done echoes it verbatim
    for (int frame = 0; frame < max_frames; ++frame) {
        uint64_t v = 0;
        if (!read_evfd(kick, v)) return frame;  // EOF/error: client went away
        if (v == 0) return frame;               // protocol violation: eventfd can never deliver 0
        Slot& s = slots[v & 1u];
        // TODO(spike step 2): poll the frame's sync_file here, then QnnGraph_execute
        // on this thread with SHARED_BUFFER tensors registered at in_off/out_off.
        std::memcpy(static_cast<char*>(s.base) + s.out_off, static_cast<char*>(s.base) + s.in_off,
                    static_cast<size_t>(s.out_off - s.in_off));
        if (!write_evfd(done, v)) return frame;
    }
    return max_frames;
}
