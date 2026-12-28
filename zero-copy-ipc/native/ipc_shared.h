#ifndef ZERO_COPY_IPC_SHARED_H
#define ZERO_COPY_IPC_SHARED_H

#include <stdatomic.h>
#include <stdint.h>

#define IPC_MAGIC 0x49504331u /* IPC1 */
#define IPC_VERSION 1u
#define IPC_MAX_READERS 16u
#define IPC_RING_CAPACITY 256u
#define IPC_MAX_PAYLOAD 2048u
#define IPC_ROLE_LENGTH 16u

typedef struct {
    _Atomic uint32_t active;
    uint32_t reader_id;
    _Atomic uint64_t read_sequence; /* next sequence not fully consumed by this reader */
    _Atomic uint64_t delivered;
    _Atomic uint64_t skipped;
    char role[IPC_ROLE_LENGTH];
} ipc_reader_slot_t;

typedef struct {
    _Atomic uint64_t sequence;
    uint32_t length;
    uint32_t reserved;
    uint8_t payload[IPC_MAX_PAYLOAD];
} ipc_record_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t ring_capacity;
    uint32_t max_payload;
    _Atomic uint64_t write_sequence;
    _Atomic uint64_t dropped;
    _Atomic uint64_t published;
    _Atomic uint32_t active_readers;
    uint32_t reserved;
    ipc_reader_slot_t readers[IPC_MAX_READERS];
    ipc_record_t ring[IPC_RING_CAPACITY];
} ipc_shared_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    char role[IPC_ROLE_LENGTH];
} ipc_hello_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t reader_slot;
    uint32_t reserved;
} ipc_welcome_t;

#endif
