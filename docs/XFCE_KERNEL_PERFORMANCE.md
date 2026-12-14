# XFCE kernel performance candidate

These are kernel changes, independent of the lightweight XFCE defaults:

* Build the gzip/SquashFS decoder with `-O2`, including cached builds.
  Cold executable and shared-library reads use this decoder. The scheduler,
  context-switch assembly and audited bootstrap flags are unchanged.
* Use a 16 ms, rather than 50 ms, graphics-owner presentation budget.
  The previous path could not notify VMware faster than about 20 Hz.
  This is a maximum notification rate, not a guaranteed desktop FPS.
  No sleep, poll/epoll timeout or readiness result is changed.
* Skip VMware hardware `SYNC` when there is no pending damage.
  Preserve damage and the FIFO drain/retry path on queue exhaustion.

No syscall success stubs, process-name exemptions, dropped screen damage,
disabled accessibility services, or changes to Linux userspace ABI are used.
The global RAM-copy implementation, GOP/PAT policy and SMP scheduling are not
modified by this candidate. This is not a fix for every source of desktop lag.

## Validation

```sh
python3 tools/test-inflate-performance.py --benchmark --sample /path/to/libgtk-3.so.0
python3 drv/video/vmware/test-fifo.py
python3 tools/test-graphics-present-budget.py
python3 tools/test-fbdev-write-damage.py
python3 tools/test-squashfs-data-cache.py
```

The CPU benchmark compares the same decoder at `-O0` and `-O2`, validates exact
output and rejects truncated streams and insufficient output buffers. A local
run measured 107.9 versus 254.1 MiB/s (2.36x). This is decoder throughput on
the host CPU, **not** application-launch speed or VMware XFCE FPS.

A separate kernel build and audited Linux-protocol image passed guest module
load/retry checks in diskless QEMU/TCG with the VMware SVGA device, 2 CPUs and
2 GiB RAM. A second ISO using the original rootfs reached the systemd welcome.
Neither test starts XFCE or establishes desktop stability. QEMU's VMware SVGA
emulation is not a real VMware hypervisor performance test.

## Comparing on VMware

Use the same VM settings, resolution and rootfs for both kernels. Measure cold
and repeated launches of the same application separately; RAM-cache benefits
must not be confused with a kernel speedup. Collect `/proc/stat` twice over the
same interval to distinguish CPU saturation from idle/wait time; merely seeing
several virtual CPUs listed does not prove that the workload uses them.

The private comparison ISO is
`/tmp/opencode/xfce-kernel-candidate/axonos.iso`. It contains the candidate kernel
and the unchanged initfs from `build/axonos.iso`, not a freshly tuned desktop.
The original ISO has not been overwritten. Real VMware frame rate, latency,
and extended SMP stability still require testing.

## Bounded page-cache reclaim follow-up

The old cache started a full oldest-page search at 32768 entries (128 MiB).
Every miss above that target traversed all entries, taking frame locks while
holding the page-cache lock with interrupts disabled. If mapped pages were
pinned, the search found nothing, the cache grew, and the next miss repeated
an even larger scan.

The replacement uses a separate CLOCK ring with a maximum of 64 candidates
per insertion. Hits mark a second-chance bit. Mapped frames (`refs != 1`) and
DSM entries are not evicted. Invalidation removes entries from both the hash
chains and the ring under the same lock, so the reclaim cursor cannot retain
a freed entry. The cache target remains soft, as before: pinned pages are not
silently discarded to enforce a capacity limit.

`python3 tools/test-pagecache-reclaim.py` exercises the actual cache source
with ASan/UBSan, including pinned entries, second chances, cursor deletion,
last-entry removal, shared hits and generation invalidation. In a 32768-page
pinned-cache test, 1024 failed reclaim calls made 32768 frame-reference checks,
instead of the old 33554432.

`tools/pagecache-guest-probe.c` is a private PID1 fixture, not a desktop init.
In diskless BIOS/QEMU/TCG with VMware SVGA, 4 GiB RAM and 2 CPUs, its 144 MiB
shared-file mapping, page writes, alias coherence and unmap checks passed.
The fill took 14347 ms. With the previous kernel and the same fixture, the
mapping did not finish before a 120-second whole-guest timeout (the probe
started after the roughly 3-second boot). This is not a VMware hypervisor or
XFCE session startup benchmark.

### Confirmed memory capacity limitation

The same 4 GiB guest reports firmware RAM as 4095 MiB but `/proc/meminfo`
contains `MemTotal: 1285104 kB` (about 1255 MiB). This is not a fastfetch-only
bug: the ordinary allocators actually manage that smaller pool. Roughly
1543 MiB below the frame-pool floor are excluded because user virtual mappings
overlap those identity aliases. RAM remapped above 4 GiB is also excluded by
the default PMM; the initfs occupies additional reserved RAM.

Do not “fix” this by reporting firmware capacity as allocatable RAM or by
enabling the single-CPU experimental high-user-frame path for an SMP desktop.
General physical-memory/direct-map support remains separate unfinished work.
