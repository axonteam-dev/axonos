# Linux 6.6 module ABI test fixture

`hello.S` is a hand-written ET_REL fixture shaped like a Linux 6.6 x86-64
module. It includes `.modinfo`, a 1152-byte `.gnu.linkonce.this_module` with
modpost-style `init`/`exit` pointers, `printk` relocations and GPL license.

Assemble it with:

```sh
as --64 -o hello.ko tools/kmod-test/hello.S
```

Load it at boot by placing it at `/lib/modules/hello.ko` in the initfs and
adding `hello` to `/etc/modules`. A successful boot logs:

```
KMOD_TEST: hello init
kmod: loaded hello
```

This fixture is not proof of general Linux module compatibility. A real Linux
6.6 `hello.ko` built without `CONFIG_MODVERSIONS` was also verified in QEMU;
modules with `CONFIG_MODVERSIONS`, parameters, or APIs outside the curated
export table are rejected rather than partially linked.
Module unloading is disabled until references, callbacks, and registrations
can be tracked safely; a loaded module remains resident until shutdown.

## CRC profile preparation

`gen-symvers-profile.py` can extract named CRCs and `module_layout` from a
specific Linux 6.6 build's `Module.symvers`, recording hashes of that file and
its `CONFIG_MODVERSIONS=y` configuration. Run its host-only checks with
`python3 tools/kmod-test/test-symvers-profile.py`. The generated JSON is not
consumed by the loader yet: it does not establish that AxonOS implements the
corresponding Linux ABI or that the module layout matches the recorded config.
`CONFIG_MODVERSIONS` modules remain unsupported.

For host-only negative ELF tests, run
`python3 tools/kmod-test/test-loader-host.py`. It compiles the loader with host
stubs and checks malformed inputs and unsupported sections without executing
module code. It is not a substitute for a guest runtime test.
