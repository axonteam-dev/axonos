/* cc -std=gnu11 -Wall -Wextra -Werror tools/test-autofs-ioctl.c -o /tmp/opencode/test-autofs-ioctl */
#ifdef AUTOFS_UAPI_HEADER
#include AUTOFS_UAPI_HEADER
#else
#include <linux/auto_dev-ioctl.h>
#endif
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "../inc/autofs_ioctl.h"

#if !defined(__x86_64__) || defined(__ILP32__)
#error "This test verifies the Linux x86-64 LP64 ABI"
#endif

#define CHECK_FIELD(field, expected) \
  _Static_assert (offsetof (struct axon_autofs_dev_ioctl, field) == (expected), #field " offset"); \
  _Static_assert (offsetof (struct axon_autofs_dev_ioctl, field) == \
                  offsetof (struct autofs_dev_ioctl, field), #field " UAPI offset"); \
  _Static_assert (sizeof (((struct axon_autofs_dev_ioctl *) 0)->field) == \
                  sizeof (((struct autofs_dev_ioctl *) 0)->field), #field " UAPI size")

_Static_assert (sizeof (struct axon_autofs_dev_ioctl) == 24, "header size");
_Static_assert (sizeof (struct axon_autofs_dev_ioctl) == sizeof (struct autofs_dev_ioctl), "UAPI size");
_Static_assert (_Alignof (struct axon_autofs_dev_ioctl) == _Alignof (struct autofs_dev_ioctl), "UAPI alignment");
_Static_assert (offsetof (struct axon_autofs_dev_ioctl, path) == 24, "path offset");
_Static_assert (offsetof (struct axon_autofs_dev_ioctl, path) == offsetof (struct autofs_dev_ioctl, path), "UAPI path");
CHECK_FIELD (ver_major, 0);
CHECK_FIELD (ver_minor, 4);
CHECK_FIELD (size, 8);
CHECK_FIELD (ioctlfd, 12);
CHECK_FIELD (protover.version, 16);
CHECK_FIELD (protosubver.sub_version, 16);
CHECK_FIELD (openmount.devid, 16);
CHECK_FIELD (ready.token, 16);
CHECK_FIELD (fail.token, 16);
CHECK_FIELD (fail.status, 20);
CHECK_FIELD (setpipefd.pipefd, 16);
CHECK_FIELD (timeout.timeout, 16);
CHECK_FIELD (requester.uid, 16);
CHECK_FIELD (requester.gid, 20);
CHECK_FIELD (expire.how, 16);
CHECK_FIELD (askumount.may_umount, 16);
CHECK_FIELD (ismountpoint.in.type, 16);
CHECK_FIELD (ismountpoint.out.devid, 16);
CHECK_FIELD (ismountpoint.out.magic, 20);
_Static_assert (AXON_AUTOFS_DEV_IOCTL_VERSION_MAJOR == AUTOFS_DEV_IOCTL_VERSION_MAJOR, "major");
_Static_assert (AXON_AUTOFS_DEV_IOCTL_VERSION_MINOR == AUTOFS_DEV_IOCTL_VERSION_MINOR, "minor");

#define CHECK_IOCTL(name, nr) \
  _Static_assert ((int) AXON_AUTOFS_DEV_IOCTL_##name##_CMD == (nr), #name " command"); \
  _Static_assert ((int) AXON_AUTOFS_DEV_IOCTL_##name##_CMD == (int) AUTOFS_DEV_IOCTL_##name##_CMD, #name " UAPI command"); \
  _Static_assert (AXON_AUTOFS_DEV_IOCTL_##name == (0xc0189300U | (nr)), #name " number"); \
  _Static_assert (AXON_AUTOFS_DEV_IOCTL_##name == AUTOFS_DEV_IOCTL_##name, #name " UAPI number")
CHECK_IOCTL (VERSION, 0x71);
CHECK_IOCTL (PROTOVER, 0x72);
CHECK_IOCTL (PROTOSUBVER, 0x73);
CHECK_IOCTL (OPENMOUNT, 0x74);
CHECK_IOCTL (CLOSEMOUNT, 0x75);
CHECK_IOCTL (READY, 0x76);
CHECK_IOCTL (FAIL, 0x77);
CHECK_IOCTL (SETPIPEFD, 0x78);
CHECK_IOCTL (CATATONIC, 0x79);
CHECK_IOCTL (TIMEOUT, 0x7a);
CHECK_IOCTL (REQUESTER, 0x7b);
CHECK_IOCTL (EXPIRE, 0x7c);
CHECK_IOCTL (ASKUMOUNT, 0x7d);
CHECK_IOCTL (ISMOUNTPOINT, 0x7e);

int
main (void)
{
  struct
  {
    union
    {
      struct axon_autofs_dev_ioctl axon;
      struct autofs_dev_ioctl linux_ioctl;
    };
    char path[8];
  } a, b;

  memset (&a, 0xa5, sizeof (a));
  memset (&b, 0xa5, sizeof (b));
  axon_init_autofs_dev_ioctl (&a.axon);
  init_autofs_dev_ioctl (&b.linux_ioctl);
  if (strcmp (AXON_AUTOFS_DEVICE_NAME, AUTOFS_DEVICE_NAME) != 0
      || memcmp (&a, &b, sizeof (a)) != 0
      || a.axon.ver_major != 1 || a.axon.ver_minor != 1
      || a.axon.size != 24 || a.axon.ioctlfd != -1
      || (unsigned char) a.path[0] != 0xa5)
    {
      fputs ("FAIL: autofs ioctl initialization\n", stderr);
      return 1;
    }
  puts ("PASS: Linux x86-64 autofs device ioctl ABI");
  return 0;
}
