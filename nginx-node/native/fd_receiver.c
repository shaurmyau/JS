#define _GNU_SOURCE
#include <node_api.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_PACKET (64u * 1024u)
#define MAX_RIGHTS 8
#define MAX_FDS 256

typedef struct {
    napi_deferred deferred;
    napi_async_work work;
    int timeout_ms;
    int ready_fd;
    int error_no;
} wait_job_t;

static int epoll_fd = -1;
static int registered_fds[MAX_FDS];
static size_t registered_count;

static int has_fd(const int *fds, size_t count, int fd)
{
    size_t i;
    for (i = 0; i < count; i++) if (fds[i] == fd) return 1;
    return 0;
}

static int update_epoll(const int *fds, size_t count)
{
    size_t i, kept = 0;
    struct epoll_event event;

    if (epoll_fd == -1) {
        epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd == -1) return -1;
    }
    for (i = 0; i < registered_count; i++) {
        if (has_fd(fds, count, registered_fds[i])) {
            registered_fds[kept++] = registered_fds[i];
        } else {
            (void) epoll_ctl(epoll_fd, EPOLL_CTL_DEL, registered_fds[i], NULL);
        }
    }
    registered_count = kept;

    memset(&event, 0, sizeof(event));
    event.events = EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR;
    for (i = 0; i < count; i++) {
        int rc;
        event.data.fd = fds[i];
        if (has_fd(registered_fds, registered_count, fds[i])) {
            rc = epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fds[i], &event);
            if (rc == -1 && errno == ENOENT) rc = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fds[i], &event);
        } else {
            rc = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fds[i], &event);
            if (rc == -1 && errno == EEXIST) rc = epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fds[i], &event);
        }
        if (rc == -1) return -1;
        if (!has_fd(registered_fds, registered_count, fds[i])) {
            if (registered_count == MAX_FDS) { errno = ENOSPC; return -1; }
            registered_fds[registered_count++] = fds[i];
        }
    }
    return 0;
}

static void cleanup_epoll(void *data)
{
    (void) data;
    if (epoll_fd >= 0) close(epoll_fd);
    epoll_fd = -1;
    registered_count = 0;
}

static void throw_errno(napi_env env, const char *what)
{
    char message[256];
    snprintf(message, sizeof(message), "%s: %s", what, strerror(errno));
    napi_throw_error(env, NULL, message);
}

static void close_rights(struct msghdr *msg)
{
    struct cmsghdr *cmsg;
    for (cmsg = CMSG_FIRSTHDR(msg); cmsg; cmsg = CMSG_NXTHDR(msg, cmsg)) {
        size_t count, i;
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS
            || cmsg->cmsg_len < CMSG_LEN(0)) continue;
        count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (i = 0; i < count; i++) {
            int fd;
            memcpy(&fd, (char *) CMSG_DATA(cmsg) + i * sizeof(int), sizeof(fd));
            close(fd);
        }
    }
}

static napi_value js_listen(napi_env env, napi_callback_info info)
{
    size_t argc = 1, length = 0;
    napi_value argv[1], result;
    struct sockaddr_un address;
    char *path;
    int fd;

    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_string_utf8(env, argv[0], NULL, 0, &length) != napi_ok
        || length == 0 || length >= sizeof(address.sun_path)) {
        napi_throw_type_error(env, NULL, "listen(path): invalid Unix socket path");
        return NULL;
    }
    path = calloc(length + 1, 1);
    if (path == NULL) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
    napi_get_value_string_utf8(env, argv[0], path, length + 1, &length);

    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd == -1) { free(path); throw_errno(env, "socket"); return NULL; }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, length + 1);
    unlink(path);
    if (bind(fd, (struct sockaddr *) &address,
             (socklen_t) (offsetof(struct sockaddr_un, sun_path) + length + 1)) == -1
        || chmod(path, 0600) == -1 || listen(fd, 128) == -1) {
        int saved = errno;
        close(fd); unlink(path); free(path); errno = saved;
        throw_errno(env, "bind/listen");
        return NULL;
    }
    free(path);
    napi_create_int32(env, fd, &result);
    return result;
}

static napi_value js_accept(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1], result;
    int listener, fd;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_int32(env, argv[0], &listener) != napi_ok) {
        napi_throw_type_error(env, NULL, "accept(fd): expected integer descriptor");
        return NULL;
    }
    fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        napi_create_int32(env, -1, &result);
        return result;
    }
    if (fd == -1) { throw_errno(env, "accept4"); return NULL; }
    napi_create_int32(env, fd, &result);
    return result;
}

static napi_value js_recv(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1], result, buffer, fd_value;
    int socket_fd, received_fd = -1, rights_count = 0;
    uint8_t probe;
    struct iovec peek_iov = { .iov_base = &probe, .iov_len = sizeof(probe) };
    struct msghdr peek_msg;
    struct iovec iov;
    struct msghdr msg;
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int) * MAX_RIGHTS)]; } control;
    struct cmsghdr *cmsg;
    ssize_t packet_size, n;
    uint8_t discard[1];

    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_int32(env, argv[0], &socket_fd) != napi_ok) {
        napi_throw_type_error(env, NULL, "recv(fd): expected integer descriptor");
        return NULL;
    }

    /* MSG_PEEK|MSG_TRUNC returns the next SOCK_SEQPACKET message size without
       consuming its SCM_RIGHTS control message or copying the payload. */
    memset(&peek_msg, 0, sizeof(peek_msg));
    peek_msg.msg_iov = &peek_iov;
    peek_msg.msg_iovlen = 1;
    packet_size = recvmsg(socket_fd, &peek_msg, MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
    if (packet_size == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        napi_get_null(env, &result);
        return result;
    }
    if (packet_size == 0) { napi_get_null(env, &result); return result; }
    if (packet_size == -1) { throw_errno(env, "recvmsg(MSG_PEEK)"); return NULL; }

    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    if ((size_t) packet_size > MAX_PACKET) {
        iov.iov_base = discard;
        iov.iov_len = sizeof(discard);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        (void) recvmsg(socket_fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC | MSG_TRUNC);
        close_rights(&msg);
        napi_throw_range_error(env, NULL, "control packet exceeds 64 KiB");
        return NULL;
    }

    if (napi_create_buffer(env, (size_t) packet_size, (void **) &iov.iov_base, &buffer) != napi_ok) {
        napi_throw_error(env, NULL, "could not allocate control packet buffer");
        return NULL;
    }
    iov.iov_len = (size_t) packet_size;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    n = recvmsg(socket_fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        napi_get_null(env, &result);
        return result;
    }
    if (n <= 0 || n != packet_size || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        close_rights(&msg);
        if (n == -1) { throw_errno(env, "recvmsg"); return NULL; }
        napi_throw_error(env, NULL, "truncated or changed SOCK_SEQPACKET message");
        return NULL;
    }

    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        size_t count, i;
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS
            || cmsg->cmsg_len < CMSG_LEN(0)) continue;
        count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (i = 0; i < count; i++) {
            int candidate;
            memcpy(&candidate, (char *) CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
            rights_count++;
            if (received_fd < 0) received_fd = candidate;
            else close(candidate);
        }
    }
    if (rights_count != 1 || received_fd < 0) {
        if (received_fd >= 0) close(received_fd);
        napi_throw_error(env, NULL, "SCM_RIGHTS packet must contain exactly one descriptor");
        return NULL;
    }
    if (napi_create_object(env, &result) != napi_ok) {
        close(received_fd);
        napi_throw_error(env, NULL, "could not allocate packet object");
        return NULL;
    }
    napi_create_int32(env, received_fd, &fd_value);
    napi_set_named_property(env, result, "payload", buffer);
    napi_set_named_property(env, result, "fd", fd_value);
    return result;
}

static void wait_execute(napi_env env, void *data)
{
    wait_job_t *job = data;
    struct epoll_event event;
    int rc;
    (void) env;
    job->ready_fd = -1;
    do { rc = epoll_wait(epoll_fd, &event, 1, job->timeout_ms); }
    while (rc == -1 && errno == EINTR);
    if (rc == -1) job->error_no = errno;
    else if (rc > 0) job->ready_fd = event.data.fd;
}

static void wait_complete(napi_env env, napi_status status, void *data)
{
    wait_job_t *job = data;
    napi_value value;
    if (status != napi_ok || job->error_no) {
        napi_value message;
        char text[256];
        snprintf(text, sizeof(text), "epoll_wait: %s",
                 strerror(job->error_no ? job->error_no : ECANCELED));
        napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &message);
        napi_reject_deferred(env, job->deferred, message);
    } else {
        napi_create_int32(env, job->ready_fd, &value);
        napi_resolve_deferred(env, job->deferred, value);
    }
    napi_delete_async_work(env, job->work);
    free(job);
}

static napi_value js_wait_readable(napi_env env, napi_callback_info info)
{
    size_t argc = 2, i;
    uint32_t length;
    napi_value argv[2], promise, name, element;
    int fds[MAX_FDS];
    wait_job_t *job;

    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 2 || napi_get_array_length(env, argv[0], &length) != napi_ok
        || length == 0 || length > MAX_FDS) {
        napi_throw_type_error(env, NULL, "waitReadable(fds, timeoutMs): expected 1..256 descriptors");
        return NULL;
    }
    for (i = 0; i < length; i++) {
        if (napi_get_element(env, argv[0], (uint32_t) i, &element) != napi_ok
            || napi_get_value_int32(env, element, &fds[i]) != napi_ok || fds[i] < 0) {
            napi_throw_type_error(env, NULL, "fds must contain non-negative integers");
            return NULL;
        }
    }
    if (update_epoll(fds, length) == -1) { throw_errno(env, "epoll_ctl"); return NULL; }

    job = calloc(1, sizeof(*job));
    if (!job) { napi_throw_error(env, NULL, "out of memory"); return NULL; }
    job->timeout_ms = -1;
    (void) napi_get_value_int32(env, argv[1], &job->timeout_ms);
    if (napi_create_promise(env, &job->deferred, &promise) != napi_ok
        || napi_create_string_utf8(env, "mcp-fd-epoll-wait", NAPI_AUTO_LENGTH, &name) != napi_ok
        || napi_create_async_work(env, NULL, name, wait_execute, wait_complete, job, &job->work) != napi_ok) {
        free(job); napi_throw_error(env, NULL, "could not create epoll wait"); return NULL;
    }
    if (napi_queue_async_work(env, job->work) != napi_ok) {
        napi_delete_async_work(env, job->work);
        free(job); napi_throw_error(env, NULL, "could not queue epoll wait"); return NULL;
    }
    return promise;
}

static napi_value init(napi_env env, napi_value exports)
{
    napi_value fn;
#define EXPORT_FN(name, callback) do { \
    napi_create_function(env, name, NAPI_AUTO_LENGTH, callback, NULL, &fn); \
    napi_set_named_property(env, exports, name, fn); \
} while (0)
    EXPORT_FN("listen", js_listen);
    EXPORT_FN("accept", js_accept);
    EXPORT_FN("recv", js_recv);
    EXPORT_FN("waitReadable", js_wait_readable);
#undef EXPORT_FN
    (void) napi_add_env_cleanup_hook(env, cleanup_epoll, NULL);
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
