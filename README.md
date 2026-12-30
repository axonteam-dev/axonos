[Build instructions](docs/BUILDING.md)

```text
axonOS is an operating system created in Russia with the GNU GRUB bootloader and a kernel built on Linux semantics. This operating system is intended to be a more secure alternative to the Linux kernel (or at least to the kernel of any given distribution), but **for now** the project is under development, and the system **cannot** yet be a full replacement for GNU/Linux.

The target platforms for which axonOS is intended are servers, or virtual machines (such as QEMU, VMware, ESXi, Xen, and others); on real hardware, the system may run considerably slower.

Every day axonOS gets better, with new features and capabilities appearing, and each of you can make a meaningful contribution to the system. But before you contribute, you **should** read the information about styles, rules, and specifics in docs/CODING_STYLE.md and CONTRIBUTING.md. The main thing is not absolute skill and knowledge in OSDev, but desire and enthusiasm (though knowledge wouldn't hurt :D).

**If you found a bug**, be sure to post it in the issues; the developers will see it and fix it as soon as possible. If you are a developer, write about it in the Axon Team chat.
```

## Future plans: Axon AI Engine

**This is a research plan. The API and runtime are not available yet.**

We want to make it easier to run language models locally, especially on servers
that also handle everyday business workloads. For example, a company could run
an internal assistant without sending documents to the cloud. A long prompt
shouldn't make the database sluggish or leave an administrator waiting for SSH.

Our first priority is reliable memory management and multithreading in the
AxonOS kernel. Once those foundations are stable, we plan to explore an open
API that lets AI software tell the OS what resources it needs. We'd start with
a CPU backend for GGML and llama.cpp, then explore integration with Ollama.
GPU and NPU support would depend on available drivers and backends for each
device. Each runtime would need an integration to benefit from the API.

Here's what we'd like to test:

- **Use less memory.** Let authorized applications and containers share one
  read-only copy of a model's weights while keeping prompts and conversation
  caches private. Measure how much this saves beyond ordinary file mapping.
- **Run larger models on machines with limited RAM.** Try loading the next
  layer's weights while the current layer is computing. Measure when this
  helps and when storage or memory bandwidth gets in the way.
- **Keep other services responsive.** Let the runtime report when it's
  processing a prompt or generating tokens so the OS can adjust CPU placement
  and memory allocation as demand changes.

For kernel security, model parsing and computation would stay in user space.
The kernel would enforce resource limits and isolation. The runtime would
choose compute backends, batch requests and manage each conversation's cache.

### How we'll measure progress

We'll compare AxonOS with a tuned Linux system running the same llama.cpp
version, model, quantization and workload on identical hardware. We'll measure
time to first token, tokens per second, memory use, energy consumption and
how quickly other services respond under load.

Memory bandwidth often limits generation speed, and an extra API can add
overhead. A repeatable 15–25% gain in generation speed without sacrificing
output quality, stability or energy efficiency would be a meaningful result.
That's a research target, not a benchmark result or a promised speedup.
