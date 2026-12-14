/* Validation for the Linux autofs device-control interface. */
#include <autofs_ioctl.h>

#if (defined(AUTOFS_FS) && AUTOFS_FS) || (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL)
#define AUTOFS_EINVAL 22
#define AUTOFS_ENAMETOOLONG 36
#define AUTOFS_EOPNOTSUPP 95
#define AUTOFS_PATH_MAX 4096u

int
axon_autofs_validate_ioctl (unsigned int command, void *buffer,
                             size_t buffer_size)
{
  struct axon_autofs_dev_ioctl *param = buffer;
  unsigned int number = command & 0xffu;
  uint32_t major, minor;
  size_t i, length;
  int have_slash = 0;

  if (!param || buffer_size < AXON_AUTOFS_DEV_IOCTL_SIZE)
    return -AUTOFS_EINVAL;
  if (param->size < AXON_AUTOFS_DEV_IOCTL_SIZE)
    return -AUTOFS_EINVAL;
  if (param->size > AXON_AUTOFS_DEV_IOCTL_SIZE + AUTOFS_PATH_MAX)
    return -AUTOFS_ENAMETOOLONG;
  if (param->size != buffer_size)
    return -AUTOFS_EINVAL;
  if (number < AXON_AUTOFS_DEV_IOCTL_VERSION_CMD ||
      number > AXON_AUTOFS_DEV_IOCTL_ISMOUNTPOINT_CMD ||
      command != AXON_AUTOFS_DEV_IOCTL_ENCODE (number))
    return -AUTOFS_EINVAL;

  major = param->ver_major;
  minor = param->ver_minor;
  param->ver_major = AXON_AUTOFS_DEV_IOCTL_VERSION_MAJOR;
  param->ver_minor = AXON_AUTOFS_DEV_IOCTL_VERSION_MINOR;
  if (major != AXON_AUTOFS_DEV_IOCTL_VERSION_MAJOR ||
      minor > AXON_AUTOFS_DEV_IOCTL_VERSION_MINOR)
    return -AUTOFS_EINVAL;

  length = buffer_size - AXON_AUTOFS_DEV_IOCTL_SIZE;
  if (!length)
    {
      if (number == AXON_AUTOFS_DEV_IOCTL_OPENMOUNT_CMD ||
          number == AXON_AUTOFS_DEV_IOCTL_REQUESTER_CMD ||
          number == AXON_AUTOFS_DEV_IOCTL_ISMOUNTPOINT_CMD)
        return -AUTOFS_EINVAL;
      return 0;
    }
  for (i = 0; i < length; i++)
    {
      if (!param->path[i])
        return have_slash ? 0 : -AUTOFS_EINVAL;
      if (param->path[i] == '/')
        have_slash = 1;
    }
  return -AUTOFS_EINVAL;
}

int
axon_autofs_dispatch_ioctl (unsigned int command, void *buffer, size_t length)
{
  int result = axon_autofs_validate_ioctl (command, buffer, length);
  if (result)
    return result;
  if (command == AXON_AUTOFS_DEV_IOCTL_VERSION)
    return 0;
  return -AUTOFS_EOPNOTSUPP;
}
#endif
