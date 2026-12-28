static int open_reader(const char *socket_path, const char *role, ipc_reader_t **out)
{
    ipc_reader_t *reader = NULL;
    struct sockaddr_un address;
    ipc_hello_t hello;
    ipc_welcome_t welcome;
    struct stat status;
    size_t path_length = strlen(socket_path);
    size_t role_length = strlen(role);
    int control_fd = -1, memfd = -1, event_fd = -1;
    int saved;

    if (path_length == 0 || path_length >= sizeof(address.sun_path)
        || role_length == 0 || role_length >= IPC_ROLE_LENGTH) {
        errno = EINVAL;
        return -1;
    }
    control_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (control_fd == -1) return -1;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, socket_path, path_length + 1);
    if (connect(control_fd, (struct sockaddr *) &address,
                (socklen_t) (offsetof(struct sockaddr_un, sun_path) + path_length + 1)) == -1) goto fail;

    memset(&hello, 0, sizeof(hello));
    hello.magic = IPC_MAGIC;
    hello.version = IPC_VERSION;
    memcpy(hello.role, role, role_length);
    if (send(control_fd, &hello, sizeof(hello), MSG_NOSIGNAL) != (ssize_t) sizeof(hello)) goto fail;
    if (receive_welcome(control_fd, &welcome, &memfd, &event_fd) == -1) goto fail;
    if (welcome.magic != IPC_MAGIC || welcome.version != IPC_VERSION
        || welcome.reader_slot >= IPC_MAX_READERS) { errno = EPROTO; goto fail; }
    if (fstat(memfd, &status) == -1 || status.st_size < (off_t) sizeof(ipc_shared_t)) goto fail;

    reader = calloc(1, sizeof(*reader));
    if (reader == NULL) { errno = ENOMEM; goto fail; }
    reader->control_fd = control_fd;
    reader->memfd = memfd;
    reader->event_fd = event_fd;
    reader->epoll_fd = -1;
    reader->map_size = sizeof(ipc_shared_t);
    reader->slot = welcome.reader_slot;
    reader->shared = mmap(NULL, reader->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    if (reader->shared == MAP_FAILED) { reader->shared = NULL; goto fail_reader; }
    if (reader->shared->magic != IPC_MAGIC || reader->shared->version != IPC_VERSION
        || reader->shared->ring_capacity != IPC_RING_CAPACITY
        || reader->shared->max_payload != IPC_MAX_PAYLOAD
        || !atomic_is_lock_free(&reader->shared->write_sequence)
        || !atomic_is_lock_free(&reader->shared->readers[0].read_sequence)
        || atomic_load_explicit(&reader->shared->readers[reader->slot].active, memory_order_acquire) == 0) {
        errno = EPROTO;
        goto fail_reader;
    }
    reader->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (reader->epoll_fd == -1
        || add_epoll_fd(reader->epoll_fd, event_fd, EPOLLIN | EPOLLERR)
        || add_epoll_fd(reader->epoll_fd, control_fd, EPOLLRDHUP | EPOLLHUP | EPOLLERR)) goto fail_reader;

    atomic_init(&reader->references, 1);
    atomic_init(&reader->closed, 0);
    reader->pending = 0;
    reader->outstanding_active = 0;
    reader->writer_closed = 0;
    *out = reader;
    return 0;

fail_reader:
    saved = errno;
    if (reader != NULL) {
        if (reader->epoll_fd >= 0) close(reader->epoll_fd);
        if (reader->shared != NULL) munmap(reader->shared, reader->map_size);
        free(reader);
    }
    errno = saved;
fail:
    saved = errno;
    if (control_fd >= 0) close(control_fd);
    if (memfd >= 0) close(memfd);
    if (event_fd >= 0) close(event_fd);
    errno = saved;
    return -1;
}

static napi_value js_open_reader(napi_env env, napi_callback_info info)
{
    size_t argc = 2, path_length = 0, role_length = 0;
    napi_value argv[2], result;
    char *socket_path = NULL, *role = NULL;
    ipc_reader_t *reader = NULL;
    int rc;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 2 || get_string(env, argv[0], &socket_path, &path_length) == -1
        || get_string(env, argv[1], &role, &role_length) == -1) {
        free(socket_path); free(role);
        napi_throw_type_error(env, NULL, "openReader(socketPath, role): expected two strings");
        return NULL;
    }
    (void) path_length;
    (void) role_length;
    rc = open_reader(socket_path, role, &reader);
    free(socket_path);
    free(role);
    if (rc == -1) { throw_errno(env, "openReader", errno); return NULL; }
    if (napi_create_external(env, reader, reader_finalize, NULL, &result) != napi_ok) {
        atomic_store_explicit(&reader->closed, 1, memory_order_release);
        reader_unref(reader);
        napi_throw_error(env, NULL, "could not create native reader handle");
        return NULL;
    }
    return result;
}

static int drain_eventfd(int fd)
{
    uint64_t value;
    for (;;) {
        ssize_t n = read(fd, &value, sizeof(value));
        if (n == (ssize_t) sizeof(value)) continue;
        if (n == -1 && errno == EINTR) continue;
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n == 0) return 0;
        return -1;
    }
}

static int detect_writer_close(ipc_reader_t *reader)
{
    char byte;
    ssize_t n;
    if (reader->control_fd < 0) return 1;
    do { n = recv(reader->control_fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT); }
    while (n == -1 && errno == EINTR);
    if (n == 0) reader->writer_closed = 1;
    else if (n == -1 && errno != EAGAIN && errno != EWOULDBLOCK) reader->writer_closed = 1;
    return reader->writer_closed;
}

static void next_execute(napi_env env, void *data)
{
    next_job_t *job = data;
    ipc_reader_t *reader = job->reader;
    (void) env;
    job->status = -1;

    for (;;) {
        ipc_reader_slot_t *slot;
        uint64_t sequence, write_sequence;
        ipc_record_t *record;
        uint64_t visible;
        uint32_t length;

        if (atomic_load_explicit(&reader->closed, memory_order_acquire)) {
            job->status = 0;
            return;
        }
        slot = &reader->shared->readers[reader->slot];
        sequence = atomic_load_explicit(&slot->read_sequence, memory_order_acquire);
        write_sequence = atomic_load_explicit(&reader->shared->write_sequence, memory_order_acquire);
        if (sequence <= write_sequence) {
            record = &reader->shared->ring[(sequence - 1) % IPC_RING_CAPACITY];
            visible = atomic_load_explicit(&record->sequence, memory_order_acquire);
            if (visible != sequence) {
                snprintf(job->error, sizeof(job->error),
                         "shared-memory sequence mismatch: expected=%llu visible=%llu",
                         (unsigned long long) sequence, (unsigned long long) visible);
                return;
            }
            length = record->length;
            if (length == 0 || length > IPC_MAX_PAYLOAD) {
                snprintf(job->error, sizeof(job->error), "invalid shared-memory payload length: %u", length);
                return;
            }
            if (!ipc_json_validate_view(record->payload, length)) {
                atomic_fetch_add_explicit(&slot->skipped, 1, memory_order_relaxed);
                atomic_store_explicit(&slot->read_sequence, sequence + 1, memory_order_release);
                continue;
            }
            job->sequence = sequence;
            job->length = length;
            job->status = 1;
            return;
        }
        if (reader->writer_closed || detect_writer_close(reader)) {
            job->status = 0;
            return;
        }

        {
            struct epoll_event events[2];
            int count, i;
            do { count = epoll_wait(reader->epoll_fd, events, 2, WAIT_SLICE_MS); }
            while (count == -1 && errno == EINTR);
            if (count == -1) {
                snprintf(job->error, sizeof(job->error), "epoll_wait: %s", strerror(errno));
                return;
            }
            for (i = 0; i < count; i++) {
                if (events[i].data.fd == reader->event_fd) {
                    if (drain_eventfd(reader->event_fd) == -1) {
                        snprintf(job->error, sizeof(job->error), "eventfd read: %s", strerror(errno));
                        return;
                    }
                } else if (events[i].data.fd == reader->control_fd
                           && (events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))) {
                    (void) detect_writer_close(reader);
                }
            }
        }
    }
}
