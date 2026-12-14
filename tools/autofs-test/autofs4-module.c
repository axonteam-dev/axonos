/* AxonOS Linux-6.6-profile module front end to the native direct-v5 engine.
 * This is not the upstream Linux autofs4.ko or its internal kernel ABI. */
extern int axon_autofs_register(void);

int
axon_autofs4_module_init (void)
{
  return axon_autofs_register();
}
