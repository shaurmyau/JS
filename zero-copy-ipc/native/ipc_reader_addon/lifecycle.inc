#define _GNU_SOURCE
#include <node_api.h>
#include "ipc_shared.h"
#include "json_view.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define WAIT_SLICE_MS 200
#define CONTROL_MAX_FDS 8

typedef struct ipc_reader {
    atomic_uint references;
    atomic_int closed;
    int control_fd;
    int memfd;
    int event_fd;
    int epoll_fd;
    ipc_shared_t *shared;
    size_t map_size;
    uint32_t slot;
    int pending;
    int outstanding_active;
    uint64_t outstanding_sequence;
    int writer_closed;
} ipc_reader_t;

typedef struct {
    ipc_reader_t *reader;
    napi_async_work work;
    napi_deferred deferred;
    napi_ref reader_ref;
    uint64_t sequence;
    uint32_t length;
    int status;
    char error[192];
} next_job_t;

typedef struct {
    atomic_uint references;
    ipc_reader_t *reader;
    uint64_t sequence;
    int active;
} ipc_borrow_t;

static void reader_ref(ipc_reader_t *reader)
{
    atomic_fetch_add_explicit(&reader->references, 1, memory_order_relaxed);
}

static void reader_unref(ipc_reader_t *reader)
{
    if (atomic_fetch_sub_explicit(&reader->references, 1, memory_order_acq_rel) != 1) return;
    if (reader->control_fd >= 0) close(reader->control_fd);
    if (reader->event_fd >= 0) close(reader->event_fd);
    if (reader->memfd >= 0) close(reader->memfd);
    if (reader->epoll_fd >= 0) close(reader->epoll_fd);
    if (reader->shared != MAP_FAILED && reader->shared != NULL) munmap(reader->shared, reader->map_size);
    free(reader);
}

static void reader_close_control(ipc_reader_t *reader)
{
    if (reader->control_fd >= 0) {
        close(reader->control_fd);
        reader->control_fd = -1;
    }
}

static void reader_maybe_close_control(ipc_reader_t *reader)
{
    if (atomic_load_explicit(&reader->closed, memory_order_acquire)
        && !reader->pending && !reader->outstanding_active) {
        reader_close_control(reader);
    }
}

static void borrow_ref(ipc_borrow_t *borrow)
{
    atomic_fetch_add_explicit(&borrow->references, 1, memory_order_relaxed);
}

static void borrow_unref(ipc_borrow_t *borrow)
{
    if (atomic_fetch_sub_explicit(&borrow->references, 1, memory_order_acq_rel) != 1) return;
    reader_unref(borrow->reader);
    free(borrow);
}

static void advance_reader_slot(ipc_reader_t *reader, uint64_t sequence, int delivered)
{
    ipc_reader_slot_t *slot = &reader->shared->readers[reader->slot];
    uint64_t current = atomic_load_explicit(&slot->read_sequence, memory_order_acquire);
    if (current != sequence) return;
    atomic_store_explicit(&slot->read_sequence, sequence + 1, memory_order_release);
    atomic_fetch_add_explicit(delivered ? &slot->delivered : &slot->skipped,
                              1, memory_order_relaxed);
    if (reader->outstanding_active && reader->outstanding_sequence == sequence)
        reader->outstanding_active = 0;
}

/* Release the ring slot only after the JS sink has finished using its view. */
static void borrow_release_slot(ipc_borrow_t *borrow)
{
    if (borrow == NULL || !borrow->active) return;
    advance_reader_slot(borrow->reader, borrow->sequence, 1);
    borrow->active = 0;
    reader_maybe_close_control(borrow->reader);
}

static void buffer_finalize(napi_env env, void *data, void *hint)
{
    ipc_borrow_t *borrow = hint;
    (void) env;
    (void) data;
    borrow_release_slot(borrow);
    borrow_unref(borrow);
}

static void token_finalize(napi_env env, void *data, void *hint)
{
    (void) env;
    (void) hint;
    borrow_unref(data);
}

static void reader_finalize(napi_env env, void *data, void *hint)
{
    ipc_reader_t *reader = data;
    (void) env;
    (void) hint;
    atomic_store_explicit(&reader->closed, 1, memory_order_release);
    reader_maybe_close_control(reader);
    reader_unref(reader);
}

static void throw_errno(napi_env env, const char *what, int error_no)
{
    char message[256];
    snprintf(message, sizeof(message), "%s: %s", what, strerror(error_no));
    napi_throw_error(env, NULL, message);
}

static int get_string(napi_env env, napi_value value, char **out, size_t *length)
{
    size_t size = 0;
    char *text;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &size) != napi_ok) return -1;
    text = calloc(size + 1, 1);
    if (text == NULL) return -1;
    if (napi_get_value_string_utf8(env, value, text, size + 1, &size) != napi_ok) {
        free(text);
        return -1;
    }
    *out = text;
    *length = size;
    return 0;
}

static int receive_welcome(int control_fd, ipc_welcome_t *welcome, int *memfd, int *event_fd)
{
    struct msghdr msg;
    struct iovec iov;
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int) * CONTROL_MAX_FDS)]; } control;
    struct cmsghdr *cmsg;
    int received[CONTROL_MAX_FDS];
    size_t received_count = 0;
    ssize_t n;
    size_t i;

    for (i = 0; i < CONTROL_MAX_FDS; i++) received[i] = -1;
    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    iov.iov_base = welcome;
    iov.iov_len = sizeof(*welcome);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    do { n = recvmsg(control_fd, &msg, MSG_CMSG_CLOEXEC); }
    while (n == -1 && errno == EINTR);
    if (n != (ssize_t) sizeof(*welcome) || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            size_t count, j;
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS
                || cmsg->cmsg_len < CMSG_LEN(0)) continue;
            count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (j = 0; j < count; j++) {
                int fd;
                memcpy(&fd, (char *) CMSG_DATA(cmsg) + j * sizeof(int), sizeof(fd));
                close(fd);
            }
        }
        errno = EPROTO;
        return -1;
    }

    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        size_t count;
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS
            || cmsg->cmsg_len < CMSG_LEN(0)) continue;
        count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (i = 0; i < count; i++) {
            int candidate;
            memcpy(&candidate, (char *) CMSG_DATA(cmsg) + i * sizeof(int), sizeof(candidate));
            if (received_count < CONTROL_MAX_FDS) received[received_count++] = candidate;
            else close(candidate);
        }
    }
    if (received_count != 2) {
        for (i = 0; i < received_count; i++) close(received[i]);
        errno = EPROTO;
        return -1;
    }
    *memfd = received[0];
    *event_fd = received[1];
    return 0;
}

static int add_epoll_fd(int epoll_fd, int fd, uint32_t events)
{
    struct epoll_event event;
    memset(&event, 0, sizeof(event));
    event.events = events;
    event.data.fd = fd;
    return epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event);
}
