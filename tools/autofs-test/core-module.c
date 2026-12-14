/* Autofs protocol core demonstration module for the AxonOS kmod profile.
   This module does not register the autofs filesystem or /dev/autofs. */
#include <autofs_proto.h>

extern void printk (const char *, ...);

int
axon_autofs_core_module_init (void)
{
  axon_autofs_v5_packet_t packet;
  int result = axon_autofs_v5_packet_init (&packet,
                                            AXON_AUTOFS_PTYPE_MISSING_DIRECT,
                                            1, 0, 1, 0, 0, 1, 1,
                                            "probe", 5);
  if (result || packet.wait_queue_token != 1 || packet.len != 5)
    return -22;
  printk ("axonos_autofs_core: protocol self-test passed; no autofs filesystem registered\n");
  return 0;
}

void
axon_autofs_core_module_exit (void)
{
  printk ("axonos_autofs_core: unloaded\n");
}
