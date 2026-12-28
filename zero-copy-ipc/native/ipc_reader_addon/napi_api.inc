static napi_value make_record(napi_env env, ipc_reader_t *reader, next_job_t *job)
{
    napi_value object, buffer, token, sequence_value;
    ipc_borrow_t *borrow;
    ipc_record_t *record = &reader->shared->ring[(job->sequence - 1) % IPC_RING_CAPACITY];

    borrow = calloc(1, sizeof(*borrow));
    if (borrow == NULL) {
        napi_throw_error(env, NULL, "out of memory creating shared-memory lease");
        return NULL;
    }
    atomic_init(&borrow->references, 1); /* token external owns one reference */
    borrow->reader = reader;
    borrow->sequence = job->sequence;
    borrow->active = 1;
    reader_ref(reader);

    if (napi_create_object(env, &object) != napi_ok
        || napi_create_external(env, borrow, token_finalize, NULL, &token) != napi_ok) {
        borrow->active = 0;
        advance_reader_slot(reader, job->sequence, 0);
        borrow_unref(borrow);
        napi_throw_error(env, NULL, "could not create shared-memory lease token");
        return NULL;
    }
    borrow_ref(borrow); /* external Buffer owns a second reference */
    if (napi_create_external_buffer(env, job->length, (char *) record->payload,
                                    buffer_finalize, borrow, &buffer) != napi_ok) {
        borrow->active = 0;
        advance_reader_slot(reader, job->sequence, 0);
        borrow_unref(borrow); /* Buffer finalizer was not installed */
        napi_throw_error(env, NULL, "Node.js does not allow external Buffers in this runtime");
        return NULL;
    }
    reader->outstanding_active = 1;
    reader->outstanding_sequence = job->sequence;
    if (napi_set_named_property(env, object, "payload", buffer) != napi_ok
        || napi_set_named_property(env, object, "token", token) != napi_ok
        || napi_create_bigint_uint64(env, job->sequence, &sequence_value) != napi_ok
        || napi_set_named_property(env, object, "sequence", sequence_value) != napi_ok) {
        borrow_release_slot(borrow);
        napi_throw_error(env, NULL, "could not assemble shared-memory record");
        return NULL;
    }
    return object;
}

static void next_complete(napi_env env, napi_status status, void *data)
{
    next_job_t *job = data;
    ipc_reader_t *reader = job->reader;
    napi_value value;

    reader->pending = 0;
    if (status != napi_ok) {
        napi_value message;
        napi_create_string_utf8(env, "shared-memory read was cancelled", NAPI_AUTO_LENGTH, &message);
        napi_reject_deferred(env, job->deferred, message);
    } else if (job->status < 0) {
        napi_value message;
        napi_create_string_utf8(env,
            job->error[0] ? job->error : "shared-memory reader failed", NAPI_AUTO_LENGTH, &message);
        napi_reject_deferred(env, job->deferred, message);
    } else if (job->status == 0 || atomic_load_explicit(&reader->closed, memory_order_acquire)) {
        if (job->status == 1) {
            ipc_reader_slot_t *slot = &reader->shared->readers[reader->slot];
            atomic_store_explicit(&slot->read_sequence, job->sequence + 1, memory_order_release);
            atomic_fetch_add_explicit(&slot->skipped, 1, memory_order_relaxed);
        }
        napi_get_null(env, &value);
        napi_resolve_deferred(env, job->deferred, value);
    } else {
        value = make_record(env, reader, job);
        if (value != NULL) napi_resolve_deferred(env, job->deferred, value);
        else {
            napi_value message;
            napi_get_and_clear_last_exception(env, &message);
            napi_reject_deferred(env, job->deferred, message);
        }
    }

    reader_maybe_close_control(reader);
    napi_delete_reference(env, job->reader_ref);
    napi_delete_async_work(env, job->work);
    reader_unref(reader); /* async-work reference */
    free(job);
}

static napi_value js_next(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1], promise, name;
    ipc_reader_t *reader;
    next_job_t *job;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_external(env, argv[0], (void **) &reader) != napi_ok) {
        napi_throw_type_error(env, NULL, "next(reader): expected a native reader handle");
        return NULL;
    }
    if (atomic_load_explicit(&reader->closed, memory_order_acquire)) {
        napi_get_null(env, &promise);
        return promise;
    }
    if (reader->pending) {
        napi_throw_error(env, NULL, "only one next() call may be pending per reader");
        return NULL;
    }
    if (reader->outstanding_active) {
        napi_throw_error(env, NULL, "release the previous shared-memory record before calling next()");
        return NULL;
    }

    job = calloc(1, sizeof(*job));
    if (job == NULL) { napi_throw_error(env, NULL, "out of memory scheduling shared-memory read"); return NULL; }
    job->reader = reader;
    reader->pending = 1;
    reader_ref(reader);
    if (napi_create_promise(env, &job->deferred, &promise) != napi_ok) {
        reader->pending = 0;
        reader_unref(reader);
        free(job);
        napi_throw_error(env, NULL, "could not create shared-memory promise");
        return NULL;
    }
    if (napi_create_reference(env, argv[0], 1, &job->reader_ref) != napi_ok) {
        reader->pending = 0;
        reader_unref(reader);
        free(job);
        napi_throw_error(env, NULL, "could not retain native reader handle");
        return NULL;
    }
    if (napi_create_string_utf8(env, "ipc-shared-memory-next", NAPI_AUTO_LENGTH, &name) != napi_ok
        || napi_create_async_work(env, NULL, name, next_execute, next_complete, job, &job->work) != napi_ok) {
        napi_delete_reference(env, job->reader_ref);
        reader->pending = 0;
        reader_unref(reader);
        free(job);
        napi_throw_error(env, NULL, "could not create async shared-memory read");
        return NULL;
    }
    if (napi_queue_async_work(env, job->work) != napi_ok) {
        napi_delete_reference(env, job->reader_ref);
        napi_delete_async_work(env, job->work);
        reader->pending = 0;
        reader_unref(reader);
        free(job);
        napi_throw_error(env, NULL, "could not queue async shared-memory read");
        return NULL;
    }
    return promise;
}

static napi_value js_release(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1];
    ipc_borrow_t *borrow = NULL;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_external(env, argv[0], (void **) &borrow) != napi_ok) {
        napi_throw_type_error(env, NULL, "release(record.token): expected a shared-memory lease token");
        return NULL;
    }
    borrow_release_slot(borrow);
    {
        napi_value result;
        napi_get_undefined(env, &result);
        return result;
    }
}

static napi_value js_close(napi_env env, napi_callback_info info)
{
    size_t argc = 1;
    napi_value argv[1];
    ipc_reader_t *reader;
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    if (argc != 1 || napi_get_value_external(env, argv[0], (void **) &reader) != napi_ok) {
        napi_throw_type_error(env, NULL, "close(reader): expected a native reader handle");
        return NULL;
    }
    atomic_store_explicit(&reader->closed, 1, memory_order_release);
    reader_maybe_close_control(reader);
    {
        napi_value result;
        napi_get_undefined(env, &result);
        return result;
    }
}

static napi_value init(napi_env env, napi_value exports)
{
    napi_value fn;
#define EXPORT_FN(name, callback) do { \
    if (napi_create_function(env, name, NAPI_AUTO_LENGTH, callback, NULL, &fn) != napi_ok \
        || napi_set_named_property(env, exports, name, fn) != napi_ok) return NULL; \
} while (0)
    EXPORT_FN("openReader", js_open_reader);
    EXPORT_FN("next", js_next);
    EXPORT_FN("release", js_release);
    EXPORT_FN("close", js_close);
#undef EXPORT_FN
    return exports;
}

NAPI_MODULE(NODE_GYP_MODULE_NAME, init)
