#include <fpu.h>
#include <heap.h>
#include <klog.h>
#include <stdint.h>
#include <string.h>
#include <thread.h>

/*
 * Enable FPU/SSE and, when the CPU supports it, XSAVE + AVX (XCR0.YMM).
 *
 * glibc/openrc IFUNC paths use VEX/AVX (e.g. vmovdqu ymm) when CPUID.AVX is set.
 * Without CR4.OSXSAVE and XCR0 bit 2 those opcodes #UD in user mode.
 */

static void cpuid4(uint32_t leaf, uint32_t sub,
                   uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    asm volatile("cpuid"
                 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                 : "a"(leaf), "c"(sub));
}

enum { FPU_STATE_MAX = 4096 };
static uint8_t fpu_initial_state[FPU_STATE_MAX] __attribute__((aligned(64)));
static uint32_t fpu_state_size = 512;
static uint64_t fpu_xcr0_mask = 0x3;
static int fpu_use_xsave;
static int fpu_initial_ready;

static void fpu_save_area(void *area) {
    if (!area)
        return;
    if (fpu_use_xsave) {
        uint32_t lo = (uint32_t)fpu_xcr0_mask;
        uint32_t hi = (uint32_t)(fpu_xcr0_mask >> 32);
        asm volatile("xsave64 (%0)" :: "r"(area), "a"(lo), "d"(hi) : "memory");
    } else {
        asm volatile("fxsave64 (%0)" :: "r"(area) : "memory");
    }
}

static void fpu_restore_area(const void *area) {
    if (!area)
        return;
    if (fpu_use_xsave) {
        uint32_t lo = (uint32_t)fpu_xcr0_mask;
        uint32_t hi = (uint32_t)(fpu_xcr0_mask >> 32);
        asm volatile("xrstor64 (%0)" :: "r"(area), "a"(lo), "d"(hi) : "memory");
    } else {
        asm volatile("fxrstor64 (%0)" :: "r"(area) : "memory");
    }
}

void fpu_init_cpu(void) {
    uint64_t cr0, cr4;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~(1ULL << 2); /* EM=0: allow FPU/SSE */
    cr0 |= (1ULL << 1);  /* MP=1 */
    cr0 &= ~(1ULL << 3); /* TS=0: no lazy #NM until we implement it */
    asm volatile("mov %0, %%cr0" :: "r"(cr0) : "memory");

    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 9);  /* OSFXSR */
    cr4 |= (1ULL << 10); /* OSXMMEXCPT */

    uint32_t a1 = 0, b1 = 0, c1 = 0, d1 = 0;
    cpuid4(1, 0, &a1, &b1, &c1, &d1);
    int have_xsave = (c1 & (1u << 26)) != 0;
    int have_avx = (c1 & (1u << 28)) != 0;

    if (have_xsave)
        cr4 |= (1ULL << 18); /* OSXSAVE */

    asm volatile("mov %0, %%cr4" :: "r"(cr4) : "memory");

    if (have_xsave) {
        uint32_t xa = 0, xb = 0, xc = 0, xd = 0;
        cpuid4(0xD, 0, &xa, &xb, &xc, &xd);
        /* XCR0 must enable x87+SSE; add AVX (bit 2) when supported. */
        uint64_t xcr0 = 0x3ULL;
        if (have_avx && (xa & (1u << 2)))
            xcr0 |= (1ULL << 2);
        xcr0 &= ((uint64_t)xd << 32) | (uint64_t)xa;
        if (xcr0 < 0x3ULL)
            xcr0 = 0x3ULL;
        uint32_t lo = (uint32_t)xcr0;
        uint32_t hi = (uint32_t)(xcr0 >> 32);
        asm volatile("xsetbv" :: "c"(0), "a"(lo), "d"(hi) : "memory");
        cpuid4(0xD, 0, &xa, &xb, &xc, &xd);
        if (xb > FPU_STATE_MAX) {
            /* Keep x87+SSE only if this CPU's enabled XSAVE image is larger
             * than the bounded per-thread storage. */
            xcr0 = 0x3ULL;
            lo = (uint32_t)xcr0;
            hi = 0;
            asm volatile("xsetbv" :: "c"(0), "a"(lo), "d"(hi) : "memory");
            cpuid4(0xD, 0, &xa, &xb, &xc, &xd);
        }
        if (xb >= 512 && xb <= FPU_STATE_MAX) {
            fpu_use_xsave = 1;
            fpu_state_size = xb;
            fpu_xcr0_mask = xcr0;
        }
        static int logged;
        if (!logged) {
            logged = 1;
            klogprintf("fpu: XSAVE xcr0=0x%llx avx=%d\n",
                    (unsigned long long)xcr0, have_avx ? 1 : 0);
        }
    }

    asm volatile("fninit");
    {
        /* Default MXCSR: flush-to-zero off, denormals-are-zero off, all masks set. */
        uint32_t mxcsr = 0x1F80u;
        asm volatile("ldmxcsr %0" :: "m"(mxcsr) : "memory");
    }
    /* FNINIT does not clear XMM/YMM. Never seed new threads or a NULL signal
     * fpstate reset from whatever vector values firmware happened to leave. */
    if (fpu_use_xsave && (fpu_xcr0_mask & (1ULL << 2))) {
        asm volatile("vzeroall" ::: "memory");
    } else {
        asm volatile(
            "pxor %%xmm0, %%xmm0\n\t" "pxor %%xmm1, %%xmm1\n\t"
            "pxor %%xmm2, %%xmm2\n\t" "pxor %%xmm3, %%xmm3\n\t"
            "pxor %%xmm4, %%xmm4\n\t" "pxor %%xmm5, %%xmm5\n\t"
            "pxor %%xmm6, %%xmm6\n\t" "pxor %%xmm7, %%xmm7\n\t"
            "pxor %%xmm8, %%xmm8\n\t" "pxor %%xmm9, %%xmm9\n\t"
            "pxor %%xmm10, %%xmm10\n\t" "pxor %%xmm11, %%xmm11\n\t"
            "pxor %%xmm12, %%xmm12\n\t" "pxor %%xmm13, %%xmm13\n\t"
            "pxor %%xmm14, %%xmm14\n\t" "pxor %%xmm15, %%xmm15"
            ::: "memory");
    }
    if (!fpu_initial_ready) {
        memset(fpu_initial_state, 0, sizeof(fpu_initial_state));
        fpu_save_area(fpu_initial_state);
        fpu_initial_ready = 1;
    }
}

int fpu_thread_init(struct thread *thread) {
    if (!thread || !fpu_initial_ready)
        return -1;
    void *raw = kmalloc((size_t)fpu_state_size + 63u);
    if (!raw)
        return -1;
    uintptr_t aligned = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    thread->fpu_state_raw = raw;
    thread->fpu_state = (void *)aligned;
    memcpy(thread->fpu_state, fpu_initial_state, fpu_state_size);
    return 0;
}

void fpu_thread_destroy(struct thread *thread) {
    if (!thread)
        return;
    if (thread->fpu_state_raw)
        kfree(thread->fpu_state_raw);
    thread->fpu_state_raw = NULL;
    thread->fpu_state = NULL;
}

void fpu_thread_fork(struct thread *parent, struct thread *child) {
    if (!parent || !child || !parent->fpu_state || !child->fpu_state)
        return;
    /* fork is entered by the running parent, so memory may be stale until
     * the live hardware image is captured here. */
    fpu_save_area(parent->fpu_state);
    memcpy(child->fpu_state, parent->fpu_state, fpu_state_size);
}

void fpu_switch(struct thread *prev, struct thread *next) {
    if (!fpu_initial_ready || prev == next)
        return;
    if (prev && prev->fpu_state)
        fpu_save_area(prev->fpu_state);
    if (next && next->fpu_state)
        fpu_restore_area(next->fpu_state);
    else
        fpu_restore_area(fpu_initial_state);
}

/* Linux x86 signal fpstate uses the FXSAVE prefix, followed by XSAVE's
 * standard-format header/components when OSXSAVE is active. The software
 * descriptor occupies reserved bytes 464..511 of that prefix. */
size_t fpu_signal_image_size(void) {
    if (!fpu_initial_ready) return 0;
    return (size_t)fpu_state_size + (fpu_use_xsave ? 4u : 0u);
}

int fpu_signal_save(void *image, size_t size) {
    size_t need = fpu_signal_image_size();
    if (!image || !need || size != need || ((uintptr_t)image & 63u))
        return -1;
    memset(image, 0, need);
    fpu_save_area(image);
    if (fpu_use_xsave) {
        uint8_t *p = (uint8_t *)image;
        uint32_t magic1 = 0x46505853u, magic2 = 0x46505845u;
        uint32_t extended = (uint32_t)need, xsize = fpu_state_size;
        memcpy(p + 464, &magic1, 4);
        memcpy(p + 468, &extended, 4);
        memcpy(p + 472, &fpu_xcr0_mask, 8);
        memcpy(p + 480, &xsize, 4);
        memcpy(p + fpu_state_size, &magic2, 4);
    }
    return 0;
}

int fpu_signal_restore(const void *image, size_t size) {
    size_t need = fpu_signal_image_size();
    if (!image || !need || size != need || ((uintptr_t)image & 63u))
        return -1;
    const uint8_t *p = (const uint8_t *)image;
    uint32_t mxcsr, mxcsr_mask;
    memcpy(&mxcsr, p + 24, 4);
    memcpy(&mxcsr_mask, fpu_initial_state + 28, 4);
    if (!mxcsr_mask) mxcsr_mask = 0x0000ffbfu;
    /* FXRSTOR/XRSTOR #GP on invalid MXCSR; never trust the user mask. */
    if (mxcsr & ~mxcsr_mask) return -1;
    if (fpu_use_xsave) {
        uint64_t features, xcomp;
        uint32_t magic1, magic2, extended, xsize;
        memcpy(&magic1, p + 464, 4);
        memcpy(&extended, p + 468, 4);
        memcpy(&xsize, p + 480, 4);
        memcpy(&magic2, p + fpu_state_size, 4);
        memcpy(&features, p + 512, 8);
        memcpy(&xcomp, p + 520, 8);
        if (magic1 != 0x46505853u || magic2 != 0x46505845u ||
            extended != need || xsize != fpu_state_size ||
            (features & ~fpu_xcr0_mask) || xcomp)
            return -1;
        for (size_t i = 528; i < 576; i++)
            if (p[i]) return -1;
    }
    fpu_restore_area(image);
    return 0;
}

void fpu_signal_reset(void) {
    if (fpu_initial_ready)
        fpu_restore_area(fpu_initial_state);
}
