#define _GNU_SOURCE
#include "../native/ipc_shared.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int publish(ipc_shared_t *shared, int event_fd, uint64_t seq, const char *json)
{
    ipc_record_t *record = &shared->ring[(seq - 1) % IPC_RING_CAPACITY];
    size_t length = strlen(json);
    memcpy(record->payload, json, length);
    record->length = (uint32_t) length;
    atomic_store_explicit(&record->sequence, seq, memory_order_release);
    atomic_store_explicit(&shared->write_sequence, seq, memory_order_release);
    uint64_t one = 1;
    return write(event_fd, &one, sizeof(one)) == (ssize_t) sizeof(one) ? 0 : -1;
}

static int wait_read(ipc_shared_t *shared, uint64_t sequence)
{
    for (int i = 0; i < 500; i++) {
        if (atomic_load_explicit(&shared->readers[0].read_sequence, memory_order_acquire) >= sequence) return 0;
        usleep(10000);
    }
    return -1;
}

int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    const char *path = argv[1];
    int memfd = -1, eventfd_value = -1, listener = -1, client = -1;
    ipc_shared_t *shared = MAP_FAILED;
    struct sockaddr_un address;
    size_t map_size = sizeof(ipc_shared_t);
    memfd = memfd_create("test-memfd", MFD_CLOEXEC);
    if (memfd == -1 || ftruncate(memfd, map_size) == -1) return 3;
    shared = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (shared == MAP_FAILED) return 4;
    memset(shared, 0, map_size);
    shared->magic = IPC_MAGIC; shared->version = IPC_VERSION;
    shared->ring_capacity = IPC_RING_CAPACITY; shared->max_payload = IPC_MAX_PAYLOAD;
    atomic_init(&shared->write_sequence, 0); atomic_init(&shared->dropped, 0);
    atomic_init(&shared->published, 0); atomic_init(&shared->active_readers, 0);
    for (unsigned i = 0; i < IPC_MAX_READERS; i++) {
        atomic_init(&shared->readers[i].active, 0);
        atomic_init(&shared->readers[i].read_sequence, 1);
        atomic_init(&shared->readers[i].delivered, 0);
        atomic_init(&shared->readers[i].skipped, 0);
    }
    for (unsigned i = 0; i < IPC_RING_CAPACITY; i++) atomic_init(&shared->ring[i].sequence, 0);
    eventfd_value = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (eventfd_value == -1 || listener == -1) return 5;
    memset(&address, 0, sizeof(address)); address.sun_family = AF_UNIX;
    strncpy(address.sun_path, path, sizeof(address.sun_path) - 1);
    unlink(path);
    if (bind(listener, (struct sockaddr *)&address,
             (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1)) == -1
        || chmod(path, 0600) == -1 || listen(listener, 4) == -1) return 6;
    fprintf(stderr, "READY\n"); fflush(stderr);
    client = accept(listener, NULL, NULL);
    if (client == -1) return 7;
    ipc_hello_t hello;
    if (recv(client, &hello, sizeof(hello), 0) != (ssize_t)sizeof(hello)
        || hello.magic != IPC_MAGIC || hello.version != IPC_VERSION) return 8;
    shared->readers[0].reader_id = 1;
    memcpy(shared->readers[0].role, hello.role, strnlen(hello.role, IPC_ROLE_LENGTH - 1));
    atomic_store_explicit(&shared->readers[0].read_sequence, 1, memory_order_relaxed);
    atomic_store_explicit(&shared->readers[0].active, 1, memory_order_release);
    atomic_store_explicit(&shared->active_readers, 1, memory_order_relaxed);

    ipc_welcome_t welcome = { .magic = IPC_MAGIC, .version = IPC_VERSION, .reader_slot = 0, .reserved = 0 };
    int fds[2] = { memfd, eventfd_value };
    char control[CMSG_SPACE(sizeof(fds))];
    struct iovec iov = { .iov_base = &welcome, .iov_len = sizeof(welcome) };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg)); memset(control, 0, sizeof(control));
    msg.msg_iov = &iov; msg.msg_iovlen = 1; msg.msg_control = control; msg.msg_controllen = sizeof(control);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET; cmsg->cmsg_type = SCM_RIGHTS; cmsg->cmsg_len = CMSG_LEN(sizeof(fds));
    memcpy(CMSG_DATA(cmsg), fds, sizeof(fds));
    if (sendmsg(client, &msg, 0) != (ssize_t)sizeof(welcome)) return 9;

    if (publish(shared, eventfd_value, 1, "{\"bad\":}") == -1) return 10;
    if (publish(shared, eventfd_value, 2, "{\"value\":42}") == -1) return 11;
    if (wait_read(shared, 3) == -1) return 12;
    const char *proof = shared->ring[1].payload[2] == 'V' ? "{\"shared\":true}" : "{\"shared\":false}";
    if (publish(shared, eventfd_value, 3, proof) == -1) return 13;
    if (wait_read(shared, 4) == -1) return 14;

    atomic_store_explicit(&shared->readers[0].active, 0, memory_order_release);
    close(client); close(listener); close(eventfd_value); close(memfd);
    munmap(shared, map_size); unlink(path);
    return 0;
}
