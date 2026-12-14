/* Linux autofs v5 packet preparation. No VFS registration or daemon yet. */
#include <autofs_proto.h>
#include <string.h>

#if (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL) || (defined(AUTOFS_FS) && AUTOFS_FS)
_Static_assert(sizeof(axon_autofs_v5_packet_t) == 304, "autofs v5 ABI size");
_Static_assert(__builtin_offsetof(axon_autofs_v5_packet_t, ino) == 16, "autofs inode offset");
_Static_assert(__builtin_offsetof(axon_autofs_v5_packet_t, name) == 44, "autofs name offset");

int axon_autofs_v5_packet_init(axon_autofs_v5_packet_t *packet, int type,
                               uint32_t token, uint32_t dev, uint64_t ino,
                               uint32_t uid, uint32_t gid, uint32_t pid,
                               uint32_t tgid, const char *name, size_t name_len)
{
    if (!packet || !name || !token || name_len == 0 ||
        name_len > AXON_AUTOFS_NAME_MAX ||
        type < AXON_AUTOFS_PTYPE_MISSING_INDIRECT ||
        type > AXON_AUTOFS_PTYPE_EXPIRE_DIRECT)
        return -1;
    /* Linux also sends relative paths, notably for expiration requests. */
    for (size_t i = 0; i < name_len; i++)
        if (!name[i]) return -1;
    memset(packet, 0, sizeof(*packet));
    packet->proto_version = AXON_AUTOFS_PROTO_VERSION;
    packet->type = type;
    packet->wait_queue_token = token;
    packet->dev = dev;
    packet->ino = ino;
    packet->uid = uid;
    packet->gid = gid;
    packet->pid = pid;
    packet->tgid = tgid;
    packet->len = (uint32_t)name_len;
    memcpy(packet->name, name, name_len);
    return 0;
}
#endif
