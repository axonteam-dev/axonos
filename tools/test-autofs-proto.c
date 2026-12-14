/* Compare the AxonOS packet ABI against the host Linux UAPI. */
#include <linux/auto_fs.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../inc/autofs_proto.h"

_Static_assert(sizeof(axon_autofs_v5_packet_t) == sizeof(struct autofs_v5_packet),
               "autofs packet size");
_Static_assert(offsetof(axon_autofs_v5_packet_t, name) ==
               offsetof(struct autofs_v5_packet, name), "autofs name offset");
_Static_assert(offsetof(axon_autofs_v5_packet_t, ino) ==
               offsetof(struct autofs_v5_packet, ino), "autofs inode offset");

int main(void)
{
    axon_autofs_v5_packet_t p;
    if (axon_autofs_v5_packet_init(&p, AXON_AUTOFS_PTYPE_MISSING_DIRECT,
            1, 2, 3, 4, 5, 6, 7, "test", 4) ||
        p.proto_version != 5 || p.type != autofs_ptype_missing_direct ||
        p.wait_queue_token != 1 || p.dev != 2 || p.ino != 3 ||
        p.uid != 4 || p.gid != 5 || p.pid != 6 || p.tgid != 7 ||
        p.len != 4 || strcmp(p.name, "test"))
        return 1;
    if (axon_autofs_v5_packet_init(&p, 5, 0, 0, 0, 0, 0, 0, 0, "x", 1) == 0 ||
        axon_autofs_v5_packet_init(&p, 5, 1, 0, 0, 0, 0, 0, 0, "a/b", 3) != 0 ||
        axon_autofs_v5_packet_init(&p, 5, 1, 0, 0, 0, 0, 0, 0, "a\0b", 3) == 0 ||
        axon_autofs_v5_packet_init(&p, 2, 1, 0, 0, 0, 0, 0, 0, "x", 1) == 0 ||
        axon_autofs_v5_packet_init(&p, 5, 1, 0, 0, 0, 0, 0, 0, "x", 256) == 0)
        return 1;
    puts("PASS: autofs v5 packet ABI and invalid inputs");
    return 0;
}
