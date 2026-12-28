#define _GNU_SOURCE
#include "ipc_shared.h"
#include "json_view.h"

#include <errno.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <unistd.h>

#define MAX_EVENTS 4

typedef struct {
    uint32_t length_be;
} output_frame_t;

static volatile sig_atomic_t stopping = 0;
static void on_signal(int signo) { (void) signo; stopping = 1; }

/* The payload iovec points into mmap; the slot remains pinned until completion. */
static int writev_all(int fd, const void *header, size_t header_length,
                      const void *payload, size_t payload_length)
{
    struct iovec vectors[2] = {
        { .iov_base = (void *) header, .iov_len = header_length },
        { .iov_base = (void *) payload, .iov_len = payload_length }
    };
    int current = 0;
    while (current < 2) {
        ssize_t written = writev(fd, vectors + current, 2 - current);
        size_t remaining;
        if (written == -1 && errno == EINTR) continue;
        if (written <= 0) return -1;
        remaining = (size_t) written;
        while (current < 2 && remaining >= vectors[current].iov_len) {
            remaining -= vectors[current].iov_len;
            current++;
        }
        if (current < 2 && remaining != 0) {
            vectors[current].iov_base = (uint8_t *) vectors[current].iov_base + remaining;
            vectors[current].iov_len -= remaining;
        }
    }
    return 0;
}

static int connect_reader(const char *path)
{
    int fd;
    struct sockaddr_un address;
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof(address.sun_path)) { errno = ENAMETOOLONG; return -1; }
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd == -1) return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, length + 1);
    if (connect(fd, (struct sockaddr *) &address,
                (socklen_t) (offsetof(struct sockaddr_un, sun_path) + length + 1)) == -1) {
        int saved = errno; close(fd); errno = saved; return -1;
    }
    return fd;
}

static void close_received_fds(struct msghdr *msg)
{
    struct cmsghdr *cmsg;
    for (cmsg = CMSG_FIRSTHDR(msg); cmsg != NULL; cmsg = CMSG_NXTHDR(msg, cmsg)) {
        size_t count, i;
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS
            || cmsg->cmsg_len < CMSG_LEN(0)) continue;
        count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (i = 0; i < count; i++) {
            int received;
            memcpy(&received, (char *) CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
            close(received);
        }
    }
}

static int receive_shared_fds(int control_fd, ipc_welcome_t *welcome, int *memfd, int *event_fd)
{
    struct msghdr msg;
    struct iovec iov;
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int) * 2)];
    } control;
    struct cmsghdr *cmsg;
    int received[2] = { -1, -1 };
    int count = 0;
    ssize_t n;
    unsigned int i;

    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    iov.iov_base = welcome;
    iov.iov_len = sizeof(*welcome);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    n = recvmsg(control_fd, &msg, MSG_CMSG_CLOEXEC);
    if (n != (ssize_t) sizeof(*welcome) || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        close_received_fds(&msg);
        return -1;
    }
    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) continue;
        count = (int) ((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (i = 0; i < (unsigned int) count; i++) {
            int candidate;
            memcpy(&candidate, (char *) CMSG_DATA(cmsg) + (size_t) i * sizeof(int), sizeof(int));
            if (received[0] == -1) received[0] = candidate;
            else if (received[1] == -1) received[1] = candidate;
            else close(candidate);
        }
    }
    if (received[0] < 0 || received[1] < 0) {
        if (received[0] >= 0) close(received[0]);
        if (received[1] >= 0) close(received[1]);
        return -1;
    }
    *memfd = received[0];
    *event_fd = received[1];
    return 0;
}

static int drain_records(ipc_shared_t *shared, uint32_t slot_index)
{
    ipc_reader_slot_t *reader = &shared->readers[slot_index];
    uint64_t sequence = atomic_load_explicit(&reader->read_sequence, memory_order_acquire);
    uint64_t write_sequence = atomic_load_explicit(&shared->write_sequence, memory_order_acquire);

    while (sequence <= write_sequence) {
        ipc_record_t *record = &shared->ring[(sequence - 1) % IPC_RING_CAPACITY];
        uint64_t visible = atomic_load_explicit(&record->sequence, memory_order_acquire);
        uint32_t length;
        output_frame_t frame;

        if (visible != sequence) {
            /* A mismatch indicates corrupted/stale shared state; do not read payload. */
            fprintf(stderr, "[ipc-reader] sequence mismatch: expected=%llu visible=%llu\n",
                    (unsigned long long) sequence, (unsigned long long) visible);
            return -1;
        }
        length = record->length;
        if (length > IPC_MAX_PAYLOAD) {
            fprintf(stderr, "[ipc-reader] invalid shared record length=%u\n", length);
            return -1;
        }
        /* Parse the JSON in place: the parser only walks this mmap-backed view. */
        if (!ipc_json_validate_view(record->payload, length)) {
            fprintf(stderr, "[ipc-reader] invalid JSON skipped: sequence=%llu role=%s\n",
                    (unsigned long long) sequence, shared->readers[slot_index].role);
            atomic_fetch_add_explicit(&reader->skipped, 1, memory_order_relaxed);
        } else {
            frame.length_be = htonl(length);
            if (writev_all(STDOUT_FILENO, &frame, sizeof(frame), record->payload, length) == -1) return -1;
            atomic_fetch_add_explicit(&reader->delivered, 1, memory_order_relaxed);
        }
        /* Release the slot only after parsing or the full writev() has finished. */
        sequence++;
        atomic_store_explicit(&reader->read_sequence, sequence, memory_order_release);
        write_sequence = atomic_load_explicit(&shared->write_sequence, memory_order_acquire);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *socket_path = "/tmp/zero-copy-ipc.sock";
    const char *role = "reader";
    int control_fd = -1, memfd = -1, event_fd = -1, epfd = -1, timerfd = -1;
    ipc_welcome_t welcome;
    ipc_shared_t *shared = MAP_FAILED;
    size_t map_size = sizeof(ipc_shared_t);
    struct epoll_event events[MAX_EVENTS];
    ipc_hello_t hello;
    int rc = 1;

    if (argc == 5 && strcmp(argv[1], "--socket") == 0 && strcmp(argv[3], "--role") == 0) {
        socket_path = argv[2]; role = argv[4];
    } else {
        fprintf(stderr, "usage: ipc-reader --socket /path --role log|db|net\n");
        return 2;
    }
    if (strlen(role) >= IPC_ROLE_LENGTH) { fprintf(stderr, "role too long\n"); return 2; }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    control_fd = connect_reader(socket_path);
    if (control_fd == -1) goto done;
    memset(&hello, 0, sizeof(hello));
    hello.magic = IPC_MAGIC; hello.version = IPC_VERSION;
    memcpy(hello.role, role, strlen(role));
    if (send(control_fd, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t) sizeof(hello)) goto done;
    if (receive_shared_fds(control_fd, &welcome, &memfd, &event_fd) == -1
        || welcome.magic != IPC_MAGIC || welcome.version != IPC_VERSION
        || welcome.reader_slot >= IPC_MAX_READERS) goto done;

    shared = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (shared == MAP_FAILED || shared->magic != IPC_MAGIC || shared->version != IPC_VERSION
        || !atomic_is_lock_free(&shared->write_sequence)
        || !atomic_is_lock_free(&shared->readers[0].read_sequence)) goto done;
    if (atomic_load_explicit(&shared->readers[welcome.reader_slot].active, memory_order_acquire) == 0) goto done;

    epfd = epoll_create1(EPOLL_CLOEXEC);
    timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (epfd == -1 || timerfd == -1) goto done;
    {
        struct itimerspec timer = { .it_interval = { .tv_sec = 2, .tv_nsec = 0 },
                                    .it_value = { .tv_sec = 2, .tv_nsec = 0 } };
        if (timerfd_settime(timerfd, 0, &timer, NULL) == -1) goto done;
    }
    {
        struct epoll_event event = { .events = EPOLLIN, .data.fd = event_fd };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, event_fd, &event) == -1) goto done;
        event.data.fd = timerfd;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, timerfd, &event) == -1) goto done;
        event.events = EPOLLRDHUP | EPOLLHUP | EPOLLERR;
        event.data.fd = control_fd;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, control_fd, &event) == -1) goto done;
    }

    fprintf(stderr, "[ipc-reader:%s] READY slot=%u\n", role, welcome.reader_slot);
    rc = 0;
    while (!stopping) {
        int n = epoll_wait(epfd, events, MAX_EVENTS, -1);
        int i;
        if (n == -1) { if (errno == EINTR) continue; rc = 1; break; }
        for (i = 0; i < n; i++) {
            if (events[i].data.fd == event_fd) {
                uint64_t count;
                while (read(event_fd, &count, sizeof(count)) == (ssize_t) sizeof(count)) { }
                if (drain_records(shared, welcome.reader_slot) == -1) { rc = 1; stopping = 1; break; }
            } else if (events[i].data.fd == timerfd) {
                uint64_t expirations;
                (void) read(timerfd, &expirations, sizeof(expirations));
                /* Timerfd is a recovery tick if an eventfd notification was coalesced/lost. */
                if (drain_records(shared, welcome.reader_slot) == -1) { rc = 1; stopping = 1; break; }
            } else if (events[i].data.fd == control_fd
                       && (events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))) {
                /* Writer is shutting down: consume the final published range before exit. */
                if (drain_records(shared, welcome.reader_slot) == -1) rc = 1;
                stopping = 1;
                break;
            }
        }
    }

done:
    if (control_fd >= 0) close(control_fd);
    if (event_fd >= 0) close(event_fd);
    if (memfd >= 0) close(memfd);
    if (timerfd >= 0) close(timerfd);
    if (epfd >= 0) close(epfd);
    if (shared != MAP_FAILED) munmap(shared, map_size);
    return rc;
}
