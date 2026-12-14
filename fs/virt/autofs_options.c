/* Parser for the direct-mount portion of the Linux autofs mount ABI. */
#include <autofs_options.h>
#include <stddef.h>
#include <string.h>

#if (defined(AUTOFS_FS) && AUTOFS_FS) || (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL)
#define AUTOFS_EINVAL 22
#define AUTOFS_EOPNOTSUPP 95
#define AUTOFS_OPTIONS_LIMIT 4096u

static int
parse_uint (const char *text, size_t len, uint32_t *result)
{
  uint32_t value = 0;
  size_t i;

  if (!len)
    return -AUTOFS_EINVAL;
  for (i = 0; i < len; i++)
    {
      unsigned int digit;
      if (text[i] < '0' || text[i] > '9')
        return -AUTOFS_EINVAL;
      digit = (unsigned int) (text[i] - '0');
      if (value > (0xffffffffu - digit) / 10u)
        return -AUTOFS_EINVAL;
      value = value * 10u + digit;
    }
  *result = value;
  return 0;
}

int
axon_autofs_parse_mount_options (const char *text, uint32_t default_pgrp,
                                 uint32_t uid, uint32_t gid,
                                 struct axon_autofs_mount_options *out)
{
  struct axon_autofs_mount_options options = {
    .pipe_fd = -1, .pgrp = default_pgrp, .uid = uid, .gid = gid,
    .min_proto = 3, .max_proto = 5
  };
  unsigned int seen = 0;
  size_t total, pos = 0;

  if (!text || !out)
    return -AUTOFS_EINVAL;
  total = strnlen (text, AUTOFS_OPTIONS_LIMIT);
  if (total == AUTOFS_OPTIONS_LIMIT)
    return -AUTOFS_EINVAL;
  while (pos < total)
    {
      size_t start = pos, end, eq;
      unsigned int bit = 0;
      uint32_t value;

      while (pos < total && text[pos] != ',')
        pos++;
      end = pos;
      if (pos < total)
        pos++;
      if (start == end)
        continue;
      eq = start;
      while (eq < end && text[eq] != '=')
        eq++;
      if (eq == end)
        {
          if (end - start == 6 && !memcmp (text + start, "direct", 6))
            {
              if (seen & (1u << 6))
                return -AUTOFS_EINVAL;
              seen |= 1u << 6;
              continue;
            }
          return -AUTOFS_EOPNOTSUPP;
        }
      if (eq - start == 2 && !memcmp (text + start, "fd", 2))
        bit = 1u << 0;
      else if (eq - start == 4 && !memcmp (text + start, "pgrp", 4))
        bit = 1u << 1;
      else if (eq - start == 3 && !memcmp (text + start, "uid", 3))
        bit = 1u << 2;
      else if (eq - start == 3 && !memcmp (text + start, "gid", 3))
        bit = 1u << 3;
      else if (eq - start == 8 && !memcmp (text + start, "minproto", 8))
        bit = 1u << 4;
      else if (eq - start == 8 && !memcmp (text + start, "maxproto", 8))
        bit = 1u << 5;
      else
        return -AUTOFS_EOPNOTSUPP;
      if ((seen & bit) || parse_uint (text + eq + 1, end - eq - 1, &value))
        return -AUTOFS_EINVAL;
      seen |= bit;
      switch (bit)
        {
        case 1u << 0:
          if (value > 0x7fffffffu) return -AUTOFS_EINVAL;
          options.pipe_fd = (int) value;
          break;
        case 1u << 1: options.pgrp = value; break;
        case 1u << 2: options.uid = value; break;
        case 1u << 3: options.gid = value; break;
        case 1u << 4: options.min_proto = value; break;
        case 1u << 5: options.max_proto = value; break;
        }
    }
  if (options.pipe_fd < 0 || !options.pgrp || options.pgrp > 0x7fffffffu ||
      options.uid == 0xffffffffu || options.gid == 0xffffffffu ||
      options.min_proto > options.max_proto)
    return -AUTOFS_EINVAL;
  if (!(seen & (1u << 6)) || options.min_proto > 5 || options.max_proto < 5)
    return -AUTOFS_EOPNOTSUPP;
  *out = options;
  return 0;
}
#endif
