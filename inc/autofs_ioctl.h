#ifndef AXON_AUTOFS_IOCTL_H
#define AXON_AUTOFS_IOCTL_H

#include <stdint.h>
#include <stddef.h>

/* Linux 6.6 x86-64 autofs device-control ABI, not a device implementation.
   The ioctl encoding below is specific to Linux's x86-64 ioctl ABI. */
#define AXON_AUTOFS_DEVICE_NAME "autofs"
#define AXON_AUTOFS_DEV_IOCTL_VERSION_MAJOR 1
#define AXON_AUTOFS_DEV_IOCTL_VERSION_MINOR 1

struct axon_autofs_dev_ioctl
{
  uint32_t ver_major;
  uint32_t ver_minor;
  uint32_t size;                 /* Entire buffer, including any path. */
  int32_t ioctlfd;
  union
  {
    struct { uint32_t version; } protover;
    struct { uint32_t sub_version; } protosubver;
    struct { uint32_t devid; } openmount;
    struct { uint32_t token; } ready;
    struct { uint32_t token; int32_t status; } fail;
    struct { int32_t pipefd; } setpipefd;
    struct { uint64_t timeout; } timeout;
    struct { uint32_t uid; uint32_t gid; } requester;
    struct { uint32_t how; } expire;
    struct { uint32_t may_umount; } askumount;
    struct
    {
      union
      {
        struct { uint32_t type; } in;
        struct { uint32_t devid; uint32_t magic; } out;
      };
    } ismountpoint;
  };
  char path[];
};

#define AXON_AUTOFS_DEV_IOCTL_SIZE (sizeof (struct axon_autofs_dev_ioctl))

/* Match init_autofs_dev_ioctl: initialize only the fixed header. */
static inline void
axon_init_autofs_dev_ioctl (struct axon_autofs_dev_ioctl *p)
{
  *p = (struct axon_autofs_dev_ioctl) { 0 };
  p->ver_major = AXON_AUTOFS_DEV_IOCTL_VERSION_MAJOR;
  p->ver_minor = AXON_AUTOFS_DEV_IOCTL_VERSION_MINOR;
  p->size = AXON_AUTOFS_DEV_IOCTL_SIZE;
  p->ioctlfd = -1;
}

enum
{
  AXON_AUTOFS_DEV_IOCTL_VERSION_CMD = 0x71,
  AXON_AUTOFS_DEV_IOCTL_PROTOVER_CMD,
  AXON_AUTOFS_DEV_IOCTL_PROTOSUBVER_CMD,
  AXON_AUTOFS_DEV_IOCTL_OPENMOUNT_CMD,
  AXON_AUTOFS_DEV_IOCTL_CLOSEMOUNT_CMD,
  AXON_AUTOFS_DEV_IOCTL_READY_CMD,
  AXON_AUTOFS_DEV_IOCTL_FAIL_CMD,
  AXON_AUTOFS_DEV_IOCTL_SETPIPEFD_CMD,
  AXON_AUTOFS_DEV_IOCTL_CATATONIC_CMD,
  AXON_AUTOFS_DEV_IOCTL_TIMEOUT_CMD,
  AXON_AUTOFS_DEV_IOCTL_REQUESTER_CMD,
  AXON_AUTOFS_DEV_IOCTL_EXPIRE_CMD,
  AXON_AUTOFS_DEV_IOCTL_ASKUMOUNT_CMD,
  AXON_AUTOFS_DEV_IOCTL_ISMOUNTPOINT_CMD
};

/* _IOWR(0x93, nr, struct autofs_dev_ioctl), x86-64. */
#define AXON_AUTOFS_DEV_IOCTL_ENCODE(nr) \
  (0xc0000000U | ((unsigned int) AXON_AUTOFS_DEV_IOCTL_SIZE << 16) \
   | (0x93U << 8) | (nr))
#define AXON_AUTOFS_DEV_IOCTL_VERSION AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_VERSION_CMD)
#define AXON_AUTOFS_DEV_IOCTL_PROTOVER AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_PROTOVER_CMD)
#define AXON_AUTOFS_DEV_IOCTL_PROTOSUBVER AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_PROTOSUBVER_CMD)
#define AXON_AUTOFS_DEV_IOCTL_OPENMOUNT AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_OPENMOUNT_CMD)
#define AXON_AUTOFS_DEV_IOCTL_CLOSEMOUNT AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_CLOSEMOUNT_CMD)
#define AXON_AUTOFS_DEV_IOCTL_READY AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_READY_CMD)
#define AXON_AUTOFS_DEV_IOCTL_FAIL AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_FAIL_CMD)
#define AXON_AUTOFS_DEV_IOCTL_SETPIPEFD AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_SETPIPEFD_CMD)
#define AXON_AUTOFS_DEV_IOCTL_CATATONIC AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_CATATONIC_CMD)
#define AXON_AUTOFS_DEV_IOCTL_TIMEOUT AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_TIMEOUT_CMD)
#define AXON_AUTOFS_DEV_IOCTL_REQUESTER AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_REQUESTER_CMD)
#define AXON_AUTOFS_DEV_IOCTL_EXPIRE AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_EXPIRE_CMD)
#define AXON_AUTOFS_DEV_IOCTL_ASKUMOUNT AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_ASKUMOUNT_CMD)
#define AXON_AUTOFS_DEV_IOCTL_ISMOUNTPOINT AXON_AUTOFS_DEV_IOCTL_ENCODE (AXON_AUTOFS_DEV_IOCTL_ISMOUNTPOINT_CMD)

/* Validate a fully copied kernel buffer before dispatch. The caller must first
   copy the fixed user header, bound its size, copy that many bytes and restore
   the copied header's size to the original bounded value. Never pass a user
   pointer here. As on Linux, version fields identify the kernel interface even
   if the requested version is invalid. */
int axon_autofs_validate_ioctl (unsigned int command, void *buffer,
                                 size_t buffer_size);
int axon_autofs_dispatch_ioctl (unsigned int command, void *buffer,
                                 size_t buffer_size);

#endif
