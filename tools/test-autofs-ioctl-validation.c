#include <autofs_ioctl.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

int
main (void)
{
  union
  {
    struct axon_autofs_dev_ioctl header;
    unsigned char bytes[128];
  } buffer;
  struct axon_autofs_dev_ioctl *p = &buffer.header;

  memset (&buffer, 0, sizeof buffer);
  axon_init_autofs_dev_ioctl (p);
  assert (!axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_VERSION, p, p->size));
  assert (!axon_autofs_dispatch_ioctl (AXON_AUTOFS_DEV_IOCTL_VERSION, p, p->size));
  assert (axon_autofs_dispatch_ioctl (AXON_AUTOFS_DEV_IOCTL_READY, p, p->size) == -95);
  assert (axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_OPENMOUNT, p, p->size) == -22);
  p->size = sizeof (*p) + 5;
  memcpy (p->path, "/tmp", 5);
  assert (!axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_OPENMOUNT, p, p->size));
  memcpy (p->path, "xxxx", 5);
  assert (axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_OPENMOUNT, p, p->size) == -22);
  memcpy (p->path, "/xxxx", 5);
  assert (axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_OPENMOUNT, p, p->size) == -22);
  p->size = sizeof (*p);
  p->ver_major = 3;
  assert (axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_VERSION, p, p->size) == -22);
  assert (p->ver_major == AXON_AUTOFS_DEV_IOCTL_VERSION_MAJOR);
  assert (axon_autofs_validate_ioctl (0x1234, p, p->size) == -22);
  p->size = sizeof (*p) + 4097;
  assert (axon_autofs_validate_ioctl (AXON_AUTOFS_DEV_IOCTL_VERSION, p, p->size) == -36);
  puts ("PASS: autofs device ioctl input validation");
  return 0;
}
