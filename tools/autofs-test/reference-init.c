/* PID 1 for the disposable, diskless autofs reference guest. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int
main (void)
{
  pid_t child;
  int status;
  int console;

  if (mount ("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755") < 0)
    goto fail;
  console = open ("/dev/console", O_RDWR);
  if (console < 0)
    goto fail;
  for (int fd = 0; fd <= 2; fd++)
    if (dup2 (console, fd) < 0)
      goto fail;
  if (console > 2)
    close (console);
  if (mount ("tmpfs", "/run", "tmpfs", 0, "mode=0755") < 0)
    goto fail;
  if (access ("/dev/autofs", F_OK) != 0 &&
      mknod ("/dev/autofs", S_IFCHR | 0600, makedev (10, 235)) != 0)
    goto fail;
  child = fork ();
  if (child < 0)
    goto fail;
  if (child == 0)
    {
      if (setpgid (0, 0) != 0)
        _exit (126);
      execl ("/autofs-guest", "autofs-guest",
             "--i-am-in-a-disposable-guest", (char *) NULL);
      _exit (127);
    }
  if (waitpid (child, &status, 0) != child)
    goto fail;
  if (WIFEXITED (status) && WEXITSTATUS (status) == 0)
    puts ("AUTOFS_REFERENCE_GUEST_PASS");
  else
    puts ("AUTOFS_REFERENCE_GUEST_FAIL");
  fflush (stdout);
  sync ();
  reboot (RB_POWER_OFF);
  for (;;)
    pause ();

fail:
  puts ("AUTOFS_REFERENCE_SETUP_FAIL");
  fflush (stdout);
  reboot (RB_POWER_OFF);
  for (;;)
    pause ();
}
