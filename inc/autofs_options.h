#ifndef AXON_AUTOFS_OPTIONS_H
#define AXON_AUTOFS_OPTIONS_H

#include <stdint.h>

struct axon_autofs_mount_options
{
  int pipe_fd;
  uint32_t pgrp;
  uint32_t uid;
  uint32_t gid;
  unsigned int min_proto;
  unsigned int max_proto;
};

/* Parse systemd's direct-v5 mount options. Returns negative Linux errno.
   On error, the output structure is unchanged. */
int axon_autofs_parse_mount_options (const char *text, uint32_t default_pgrp,
                                     uint32_t uid, uint32_t gid,
                                     struct axon_autofs_mount_options *out);

#endif
