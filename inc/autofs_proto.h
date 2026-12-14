#pragma once

#include <stddef.h>
#include <stdint.h>

/* Linux x86-64 autofs v5 pipe packet ABI. This is not an autofs filesystem. */
#define AXON_AUTOFS_PROTO_VERSION 5
#define AXON_AUTOFS_PTYPE_MISSING_INDIRECT 3
#define AXON_AUTOFS_PTYPE_EXPIRE_INDIRECT 4
#define AXON_AUTOFS_PTYPE_MISSING_DIRECT 5
#define AXON_AUTOFS_PTYPE_EXPIRE_DIRECT 6
#define AXON_AUTOFS_NAME_MAX 255

typedef struct {
    int32_t proto_version;
    int32_t type;
    uint32_t wait_queue_token;
    uint32_t dev;
    uint64_t ino;
    uint32_t uid;
    uint32_t gid;
    uint32_t pid;
    uint32_t tgid;
    uint32_t len;
    char name[AXON_AUTOFS_NAME_MAX + 1];
} axon_autofs_v5_packet_t;

/* Returns 0 on success, -1 on invalid input. Token 0 is reserved. */
int axon_autofs_v5_packet_init(axon_autofs_v5_packet_t *packet, int type,
                               uint32_t token, uint32_t dev, uint64_t ino,
                               uint32_t uid, uint32_t gid, uint32_t pid,
                               uint32_t tgid, const char *name, size_t name_len);
