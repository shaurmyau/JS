#define _GNU_SOURCE
#include "ipc_shared.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_EVENTS 32
#define INPUT_CAPACITY 4096

typedef struct {
    int fd;
    int event_fd;
    int slot;
    char role[IPC_ROLE_LENGTH];
} peer_t;

static volatile sig_atomic_t stopping = 0;
static void on_signal(int signo) { (void) signo; stopping = 1; }

static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags == -1 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int add_epoll(int epfd, int fd, uint32_t events)
{
    struct epoll_event event = { .events = events, .data.fd = fd };
    return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event);
}

static int send_descriptors(int socket_fd, int memfd, int event_fd, const ipc_welcome_t *welcome)
{
    struct msghdr msg;
    struct iovec iov;
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int) * 2)];
    } control;
    struct cmsghdr *cmsg;
    int fds[2] = { memfd, event_fd };
    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    iov.iov_base = (void *) welcome;
    iov.iov_len = sizeof(*welcome);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(fds));
    memcpy(CMSG_DATA(cmsg), fds, sizeof(fds));
    return (int) sendmsg(socket_fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
}

static int create_listener(const char *path)
{
    int fd;
    struct sockaddr_un address;
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd == -1) return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, length + 1);
    unlink(path);
    if (bind(fd, (struct sockaddr *) &address,
             (socklen_t) (offsetof(struct sockaddr_un, sun_path) + length + 1)) == -1
        || chmod(path, 0600) == -1 || listen(fd, 32) == -1) {
        int saved = errno;
        close(fd);
        unlink(path);
        errno = saved;
        return -1;
    }
    return fd;
}

static int register_peer(int epfd, peer_t *peer, int memfd, ipc_shared_t *shared)
{
    ipc_hello_t hello;
    ssize_t n;
    unsigned int i;
    ipc_welcome_t welcome;
    int event_fd;
    ipc_reader_slot_t *slot;

    n = recv(peer->fd, &hello, sizeof(hello), MSG_DONTWAIT);
    if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n != (ssize_t) sizeof(hello) || hello.magic != IPC_MAGIC || hello.version != IPC_VERSION) {
        return -1;
    }
    hello.role[IPC_ROLE_LENGTH - 1] = '\0';
    for (i = 0; i < IPC_MAX_READERS; i++) {
        if (atomic_load_explicit(&shared->readers[i].active, memory_order_acquire) == 0) break;
    }
    if (i == IPC_MAX_READERS) return -1;

    event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (event_fd == -1) return -1;
    slot = &shared->readers[i];
    memset(slot->role, 0, sizeof(slot->role));
    memcpy(slot->role, hello.role, strnlen(hello.role, IPC_ROLE_LENGTH));
    slot->reader_id = i + 1;
    atomic_store_explicit(&slot->read_sequence,
        atomic_load_explicit(&shared->write_sequence, memory_order_acquire) + 1,
        memory_order_relaxed);
    atomic_store_explicit(&slot->delivered, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->skipped, 0, memory_order_relaxed);
    atomic_store_explicit(&slot->active, 1, memory_order_release);
    atomic_fetch_add_explicit(&shared->active_readers, 1, memory_order_relaxed);

    welcome.magic = IPC_MAGIC;
    welcome.version = IPC_VERSION;
    welcome.reader_slot = i;
    welcome.reserved = 0;
    if (send_descriptors(peer->fd, memfd, event_fd, &welcome) != (int) sizeof(welcome)) {
        atomic_store_explicit(&slot->active, 0, memory_order_release);
        atomic_fetch_sub_explicit(&shared->active_readers, 1, memory_order_relaxed);
        close(event_fd);
        return -1;
    }
    peer->event_fd = event_fd;
    peer->slot = (int) i;
    memcpy(peer->role, slot->role, sizeof(peer->role));
    {
        struct epoll_event event = { .events = EPOLLRDHUP | EPOLLHUP | EPOLLERR, .data.fd = peer->fd };
        if (epoll_ctl(epfd, EPOLL_CTL_MOD, peer->fd, &event) == -1) return -1;
    }
    fprintf(stderr, "[ipc-writer] reader registered: slot=%u role=%s\n", i, peer->role);
    return 1;
}

static void remove_peer(int epfd, peer_t *peer, ipc_shared_t *shared)
{
    if (peer->fd >= 0) {
        epoll_ctl(epfd, EPOLL_CTL_DEL, peer->fd, NULL);
        close(peer->fd);
    }
    if (peer->event_fd >= 0) close(peer->event_fd);
    if (peer->slot >= 0) {
        atomic_store_explicit(&shared->readers[peer->slot].active, 0, memory_order_release);
        atomic_fetch_sub_explicit(&shared->active_readers, 1, memory_order_relaxed);
        fprintf(stderr, "[ipc-writer] reader removed: slot=%d role=%s\n", peer->slot, peer->role);
    }
    memset(peer, 0, sizeof(*peer));
    peer->fd = -1;
    peer->event_fd = -1;
    peer->slot = -1;
}

static int publish_record(ipc_shared_t *shared, peer_t peers[IPC_MAX_READERS],
                          const uint8_t *payload, uint32_t length)
{
    uint64_t current, next;
    unsigned int i;
    int active = 0;

    if (length > IPC_MAX_PAYLOAD) {
        atomic_fetch_add_explicit(&shared->dropped, 1, memory_order_relaxed);
        return -1;
    }
    current = atomic_load_explicit(&shared->write_sequence, memory_order_relaxed);
    next = current + 1;

    /* Do not reuse a slot until every reader has finished consuming its previous record. */
    for (i = 0; i < IPC_MAX_READERS; i++) {
        ipc_reader_slot_t *reader = &shared->readers[i];
        uint64_t read_sequence;
        if (atomic_load_explicit(&reader->active, memory_order_acquire) == 0) continue;
        active++;
        read_sequence = atomic_load_explicit(&reader->read_sequence, memory_order_acquire);
        if (next - read_sequence >= IPC_RING_CAPACITY) {
            atomic_fetch_add_explicit(&shared->dropped, 1, memory_order_relaxed);
            return -1;
        }
    }

    (void) active;
    {
        ipc_record_t *record = &shared->ring[(next - 1) % IPC_RING_CAPACITY];
        memcpy(record->payload, payload, length);
        record->length = length;
        atomic_store_explicit(&record->sequence, next, memory_order_release);
    }
    atomic_store_explicit(&shared->write_sequence, next, memory_order_release);
    atomic_fetch_add_explicit(&shared->published, 1, memory_order_relaxed);

    for (i = 0; i < IPC_MAX_READERS; i++) {
        uint64_t one = 1;
        if (peers[i].slot >= 0 && peers[i].event_fd >= 0) {
            if (write(peers[i].event_fd, &one, sizeof(one)) == -1
                && errno != EAGAIN && errno != EINTR) {
                /* The control socket's HUP event will reclaim a dead reader. */
            }
        }
    }
    return 0;
}

static void process_input(ipc_shared_t *shared, peer_t peers[IPC_MAX_READERS],
                          uint8_t input[INPUT_CAPACITY], size_t *used, int *discarding)
{
    for (;;) {
        uint8_t *newline;
        size_t length, consumed;

        if (*discarding) {
            newline = memchr(input, '\n', *used);
            if (newline == NULL) {
                *used = 0;
                return;
            }
            consumed = (size_t) (newline - input) + 1;
            memmove(input, input + consumed, *used - consumed);
            *used -= consumed;
            *discarding = 0;
            continue;
        }

        newline = memchr(input, '\n', *used);
        if (newline == NULL) {
            if (*used > IPC_MAX_PAYLOAD) {
                atomic_fetch_add_explicit(&shared->dropped, 1, memory_order_relaxed);
                *discarding = 1;
                *used = 0;
            }
            return;
        }

        length = (size_t) (newline - input);
        if (length > 0 && input[length - 1] == '\r') length--;
        if (length > IPC_MAX_PAYLOAD) {
            atomic_fetch_add_explicit(&shared->dropped, 1, memory_order_relaxed);
        } else if (length != 0) {
            (void) publish_record(shared, peers, input, (uint32_t) length);
        }

        consumed = (size_t) (newline - input) + 1;
        memmove(input, input + consumed, *used - consumed);
        *used -= consumed;
    }
}

int main(int argc, char **argv)
{
    const char *socket_path = "/tmp/zero-copy-ipc.sock";
    int memfd = -1, listener = -1, epfd = -1, timerfd = -1;
    size_t map_size = sizeof(ipc_shared_t), input_used = 0;
    int discarding_line = 0;
    ipc_shared_t *shared = MAP_FAILED;
    peer_t peers[IPC_MAX_READERS];
    uint8_t input[INPUT_CAPACITY];
    struct epoll_event events[MAX_EVENTS];
    unsigned int i;

    if (argc == 3 && strcmp(argv[1], "--socket") == 0) socket_path = argv[2];
    else if (argc != 1) {
        fprintf(stderr, "usage: ipc-writer [--socket /path/to/socket]\n");
        return 2;
    }
    for (i = 0; i < IPC_MAX_READERS; i++) {
        peers[i].fd = peers[i].event_fd = peers[i].slot = -1;
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    memfd = memfd_create("zero-copy-ipc-ring", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (memfd == -1 || ftruncate(memfd, (off_t) map_size) == -1) goto fail;
    shared = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (shared == MAP_FAILED) goto fail;
    memset(shared, 0, map_size);
    shared->magic = IPC_MAGIC;
    shared->version = IPC_VERSION;
    shared->ring_capacity = IPC_RING_CAPACITY;
    shared->max_payload = IPC_MAX_PAYLOAD;
    atomic_init(&shared->write_sequence, 0);
    atomic_init(&shared->dropped, 0);
    atomic_init(&shared->published, 0);
    atomic_init(&shared->active_readers, 0);
    for (i = 0; i < IPC_MAX_READERS; i++) {
        atomic_init(&shared->readers[i].active, 0);
        atomic_init(&shared->readers[i].read_sequence, 1);
        atomic_init(&shared->readers[i].delivered, 0);
        atomic_init(&shared->readers[i].skipped, 0);
    }
    for (i = 0; i < IPC_RING_CAPACITY; i++) {
        atomic_init(&shared->ring[i].sequence, 0);
    }
    if (!atomic_is_lock_free(&shared->write_sequence)
        || !atomic_is_lock_free(&shared->readers[0].read_sequence)) {
        fprintf(stderr, "[ipc-writer] this CPU does not provide lock-free 64-bit shared atomics\n");
        goto fail;
    }
    if (fcntl(memfd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) == -1) goto fail;

    listener = create_listener(socket_path);
    if (listener == -1) goto fail;
    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd == -1) goto fail;
    timerfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (timerfd == -1) goto fail;
    {
        struct itimerspec timer = { .it_interval = { .tv_sec = 1, .tv_nsec = 0 },
                                    .it_value = { .tv_sec = 1, .tv_nsec = 0 } };
        if (timerfd_settime(timerfd, 0, &timer, NULL) == -1) goto fail;
    }
    if (set_nonblocking(STDIN_FILENO) == -1
        || add_epoll(epfd, listener, EPOLLIN)
        || add_epoll(epfd, STDIN_FILENO, EPOLLIN | EPOLLHUP | EPOLLERR)
        || add_epoll(epfd, timerfd, EPOLLIN)) goto fail;

    fprintf(stderr, "[ipc-writer] READY socket=%s memfd=%d bytes=%zu\n", socket_path, memfd, map_size);
    while (!stopping) {
        int n = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (n == -1) {
            if (errno == EINTR) continue;
            goto fail;
        }
        for (i = 0; i < (unsigned int) n; i++) {
            int fd = events[i].data.fd;
            uint32_t flags = events[i].events;
            if (fd == listener) {
                for (;;) {
                    int client = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
                    unsigned int j;
                    if (client == -1) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                        goto fail;
                    }
                    for (j = 0; j < IPC_MAX_READERS; j++) if (peers[j].fd == -1) break;
                    if (j == IPC_MAX_READERS) { close(client); continue; }
                    peers[j].fd = client;
                    peers[j].slot = -1;
                    peers[j].event_fd = -1;
                    if (add_epoll(epfd, client, EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR) == -1) {
                        remove_peer(epfd, &peers[j], shared);
                    }
                }
            } else if (fd == STDIN_FILENO) {
                ssize_t got;
                do {
                    got = read(STDIN_FILENO, input + input_used, INPUT_CAPACITY - input_used);
                    if (got > 0) {
                        input_used += (size_t) got;
                        process_input(shared, peers, input, &input_used, &discarding_line);
                    }
                } while (got > 0 && input_used < INPUT_CAPACITY);
                if (got == 0 || (got == -1 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                    stopping = 1;
                }
            } else if (fd == timerfd) {
                uint64_t expirations;
                (void) read(timerfd, &expirations, sizeof(expirations));
                fprintf(stderr, "[ipc-writer] published=%llu dropped=%llu readers=%u\n",
                        (unsigned long long) atomic_load_explicit(&shared->published, memory_order_relaxed),
                        (unsigned long long) atomic_load_explicit(&shared->dropped, memory_order_relaxed),
                        atomic_load_explicit(&shared->active_readers, memory_order_relaxed));
            } else {
                for (unsigned int j = 0; j < IPC_MAX_READERS; j++) {
                    if (peers[j].fd != fd) continue;
                    if (flags & EPOLLIN) {
                        int rc = register_peer(epfd, &peers[j], memfd, shared);
                        if (rc < 0) remove_peer(epfd, &peers[j], shared);
                    }
                    if (flags & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) remove_peer(epfd, &peers[j], shared);
                    break;
                }
            }
        }
    }

    for (i = 0; i < IPC_MAX_READERS; i++) if (peers[i].fd >= 0) remove_peer(epfd, &peers[i], shared);
    close(timerfd); close(epfd); close(listener); close(memfd);
    munmap(shared, map_size);
    unlink(socket_path);
    return 0;

fail:
    perror("ipc-writer");
    for (i = 0; i < IPC_MAX_READERS; i++) {
        if (peers[i].fd >= 0) remove_peer(epfd, &peers[i], shared == MAP_FAILED ? NULL : shared);
    }
    if (timerfd >= 0) close(timerfd);
    if (epfd >= 0) close(epfd);
    if (listener >= 0) close(listener);
    if (memfd >= 0) close(memfd);
    if (shared != MAP_FAILED) munmap(shared, map_size);
    unlink(socket_path);
    return 1;
}
