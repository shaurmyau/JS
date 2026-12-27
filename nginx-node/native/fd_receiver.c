#define _GNU_SOURCE
#include <node_api.h>

#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MCPFD_MAX_PACKET (256u * 1024u)
#define MCPFD_MAX_RIGHTS 8

typedef struct {
    napi_env env;
    napi_deferred deferred;
    napi_async_work work;
    int *fds;
    size_t count;
    int timeout_ms;
    int ready_fd;
    int error_no;
} wait_job_t;

static void throw_errno(napi_env env, const char *operation)
{
    char message[256];
    snprintf(message, sizeof(message), "%s: %s", operation, strerror(errno));
    napi_throw_error(env, NULL, message);
}


static void close_received_rights(struct msghdr *msg)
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

static napi_value js_listen(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1], result;
    size_t path_len = 0;
    char *path = NULL;
    int fd;
    struct sockaddr_un address;

    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_string_utf8(env, argv[0], NULL, 0, &path_len) != napi_ok
        || path_len == 0 || path_len >= sizeof(address.sun_path)) {
        napi_throw_type_error(env, NULL, "listen(path): path must fit in sockaddr_un");
        return NULL;
    }

    path = calloc(path_len + 1, 1);
    if (path == NULL) {
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
    }
    napi_get_value_string_utf8(env, argv[0], path, path_len + 1, &path_len);

    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd == -1) {
        free(path);
        throw_errno(env, "socket(AF_UNIX, SOCK_SEQPACKET)");
        return NULL;
    }

    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, path_len + 1);
    unlink(path);
    if (bind(fd, (struct sockaddr *) &address,
             (socklen_t) (offsetof(struct sockaddr_un, sun_path) + path_len + 1)) == -1
        || chmod(path, 0600) == -1 || listen(fd, 128) == -1) {
        int saved = errno;
        close(fd);
        unlink(path);
        free(path);
        errno = saved;
        throw_errno(env, "bind/listen Unix seqpacket socket");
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
        napi_throw_type_error(env, NULL, "accept(fd): fd must be an integer");
        return NULL;
    }
    fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd == -1 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        throw_errno(env, "accept4");
        return NULL;
    }
    napi_create_int32(env, fd, &result);
    return result;
}

static napi_value js_recv(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1], result, buffer, fd_value;
    int control_fd, received_fd = -1;
    uint8_t *payload;
    struct iovec iov;
    struct msghdr msg;
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int) * MCPFD_MAX_RIGHTS)];
    } control;
    struct cmsghdr *cmsg;
    ssize_t n;
    int i, count = 0;

    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_int32(env, argv[0], &control_fd) != napi_ok) {
        napi_throw_type_error(env, NULL, "recv(fd): fd must be an integer");
        return NULL;
    }
    payload = malloc(MCPFD_MAX_PACKET);
    if (payload == NULL) {
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
    }

    memset(&msg, 0, sizeof(msg));
    memset(&control, 0, sizeof(control));
    iov.iov_base = payload;
    iov.iov_len = MCPFD_MAX_PACKET;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);
    n = recvmsg(control_fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        free(payload);
        napi_get_null(env, &result);
        return result;
    }
    if (n <= 0 || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC))) {
        close_received_rights(&msg);
        free(payload);
        if (n == -1) {
            throw_errno(env, "recvmsg");
            return NULL;
        }
        napi_get_null(env, &result);
        return result;
    }

    for (cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) continue;
        count = (int) ((cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (i = 0; i < count; i++) {
            int candidate;
            memcpy(&candidate, (char *) CMSG_DATA(cmsg) + (size_t) i * sizeof(int), sizeof(int));
            if (received_fd == -1) received_fd = candidate;
            else close(candidate);
        }
    }
    if (received_fd == -1) {
        free(payload);
        napi_throw_error(env, NULL, "SCM_RIGHTS packet did not contain a file descriptor");
        return NULL;
    }

    if (napi_create_object(env, &result) != napi_ok
        || napi_create_buffer_copy(env, (size_t) n, payload, NULL, &buffer) != napi_ok) {
        free(payload);
        close(received_fd);
        napi_throw_error(env, NULL, "could not allocate Node.js packet object");
        return NULL;
    }
    free(payload);
    napi_create_int32(env, received_fd, &fd_value);
    napi_set_named_property(env, result, "payload", buffer);
    napi_set_named_property(env, result, "fd", fd_value);
    return result;
}

static void wait_execute(napi_env env, void *data)
{
    wait_job_t *job = data;
    int epfd, i, rc;
    struct epoll_event event, ready;
    (void) env;

    job->ready_fd = -1;
    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd == -1) {
        job->error_no = errno;
        return;
    }
    memset(&event, 0, sizeof(event));
    event.events = EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR;
    for (i = 0; i < (int) job->count; i++) {
        event.data.fd = job->fds[i];
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, job->fds[i], &event) == -1) {
            if (errno == EEXIST) continue;
            job->error_no = errno;
            close(epfd);
            return;
        }
    }
    do {
        rc = epoll_wait(epfd, &ready, 1, job->timeout_ms);
    } while (rc == -1 && errno == EINTR);
    if (rc == -1) job->error_no = errno;
    else if (rc > 0) job->ready_fd = ready.data.fd;
    close(epfd);
}

static void wait_complete(napi_env env, napi_status status, void *data)
{
    wait_job_t *job = data;
    napi_value value;
    if (status != napi_ok || job->error_no != 0) {
        napi_value message;
        char text[256];
        snprintf(text, sizeof(text), "epoll_wait: %s",
                 strerror(job->error_no != 0 ? job->error_no : ECANCELED));
        napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &message);
        napi_reject_deferred(env, job->deferred, message);
    } else {
        napi_create_int32(env, job->ready_fd, &value);
        napi_resolve_deferred(env, job->deferred, value);
    }
    napi_delete_async_work(env, job->work);
    free(job->fds);
    free(job);
}

static napi_value js_wait_readable(napi_env env, napi_callback_info info)
{
    size_t argc = 2, i, count;
    napi_value argv[2], promise, name, length_value, element;
    uint32_t length;
    wait_job_t *job;

    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 2 || napi_get_array_length(env, argv[0], &length) != napi_ok || length == 0) {
        napi_throw_type_error(env, NULL, "waitReadable(fds, timeoutMs): fds must be a non-empty array");
        return NULL;
    }
    job = calloc(1, sizeof(*job));
    if (job == NULL) {
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
    }
    job->env = env;
    job->count = length;
    job->fds = calloc(length, sizeof(int));
    job->timeout_ms = -1;
    if (job->fds == NULL) {
        free(job);
        napi_throw_error(env, NULL, "out of memory");
        return NULL;
    }
    for (i = 0; i < length; i++) {
        napi_get_element(env, argv[0], (uint32_t) i, &element);
        if (napi_get_value_int32(env, element, &job->fds[i]) != napi_ok || job->fds[i] < 0) {
            free(job->fds);
            free(job);
            napi_throw_type_error(env, NULL, "fds must contain non-negative integers");
            return NULL;
        }
    }
    if (napi_get_value_int32(env, argv[1], &job->timeout_ms) != napi_ok) {
        job->timeout_ms = -1;
    }

    napi_create_promise(env, &job->deferred, &promise);
    napi_create_string_utf8(env, "mcp-fd-epoll-wait", NAPI_AUTO_LENGTH, &name);
    if (napi_create_async_work(env, NULL, name, wait_execute, wait_complete, job, &job->work) != napi_ok) {
        free(job->fds);
        free(job);
        napi_throw_error(env, NULL, "could not create epoll wait work");
        return NULL;
    }
    if (napi_queue_async_work(env, job->work) != napi_ok) {
        napi_delete_async_work(env, job->work);
        free(job->fds);
        free(job);
        napi_throw_error(env, NULL, "could not queue epoll wait");
        return NULL;
    }
    return promise;
}

static napi_value init(napi_env env, napi_value exports)
{
    napi_value fn;
#define EXPORT_FN(name, function) do { \
    napi_create_function(env, name, NAPI_AUTO_LENGTH, function, NULL, &fn); \
    napi_set_named_property(env, exports, name, fn); \
} while (0)
    EXPORT_FN("listen", js_listen);
    EXPORT_FN("accept", js_accept);
    EXPORT_FN("recv", js_recv);
    EXPORT_FN("waitReadable", js_wait_readable);
#undef EXPORT_FN
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
