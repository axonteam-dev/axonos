#include <autofs_options.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

int
main (void)
{
  struct axon_autofs_mount_options o, before;
  assert (!axon_autofs_parse_mount_options (
      "fd=17,pgrp=2,minproto=5,maxproto=5,direct", 1, 100, 101, &o));
  assert (o.pipe_fd == 17 && o.pgrp == 2 && o.uid == 100 && o.gid == 101);
  assert (o.min_proto == 5 && o.max_proto == 5);
  before = o;
  assert (axon_autofs_parse_mount_options ("fd=1,pgrp=2,indirect", 1, 0, 0, &o) == -95);
  assert (!memcmp (&o, &before, sizeof o));
  assert (axon_autofs_parse_mount_options ("fd=2147483648,direct", 1, 0, 0, &o) == -22);
  assert (axon_autofs_parse_mount_options ("fd=1,fd=2,direct", 1, 0, 0, &o) == -22);
  assert (axon_autofs_parse_mount_options ("fd=1,minproto=6,maxproto=5,direct", 1, 0, 0, &o) == -22);
  assert (axon_autofs_parse_mount_options ("fd=1,maxproto=4,direct", 1, 0, 0, &o) == -95);
  assert (axon_autofs_parse_mount_options ("fd=-1,direct", 1, 0, 0, &o) == -22);
  assert (axon_autofs_parse_mount_options ("fd=1,direct,strictexpire", 1, 0, 0, &o) == -95);
  puts ("PASS: autofs direct mount options");
  return 0;
}
