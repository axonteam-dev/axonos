#include <idt.h>
#include <axonos.h>
#include <vga.h>
#include <pic.h>
#include <thread.h>
#include <rtc.h>
//#include <pit.h>
#include <stdint.h>
//#include <thread.h>
#include <stdint.h>
#include <stddef.h>
#include <apic_timer.h>
#include <apic.h>
#include <debug.h>
#include <mmio.h>
#include <klog.h>
#include <syscall.h>
#include <paging.h>
#include <mm.h>
#include <frame.h>
#include <user_map.h>
#include <user_vma.h>
#include <exec.h>
#include <vsyscall.h>
#include <keyboard.h>
#include <serial.h>
#include <string.h>
#include <boot_brk.h>
// Avoid including <cstdint> because cross-toolchain headers may not provide it; use uint64_t instead

// Forward declare C-linkage helpers from other compilation units
uint64_t dbg_saved_rbx_in;
uint64_t dbg_saved_rbx_out;
extern int syscall_pipe_watch_active;
extern void syscall_xfce_map_dump(thread_t *t);
extern void user_vma_debug_xfce_overlaps(thread_t *runner, uintptr_t va);

// локальные таблицы обработчиков (неиспользуемые предупреждения устраним использованием ниже)
static void (*irq_handlers[16])() = {NULL};
static void (*isr_handlers[256])(cpu_registers_t*) = {NULL};

static struct idt_entry_t idt[256];
static struct idt_ptr_t idt_ptr;
// сообщения об исключениях — определение для внешней декларации из idt.h
const char* exception_messages[] = {
        "Division By Zero","Debug","Non Maskable Interrupt","Breakpoint","Into Detected Overflow",
        "Out of Bounds","Invalid Opcode","No Coprocessor","Double fault","Coprocessor Segment Overrun",
        "Bad TSS","Segment not present","Stack fault","General protection fault","Page fault",
        "Unknown Interrupt","Coprocessor Fault","Alignment Fault","Machine Check",
        "Reserved","Reserved","Reserved","Reserved","Reserved","Reserved","Reserved","Reserved",
        "Reserved","Reserved","Reserved","Reserved","Reserved"
};

static inline void read_crs(uint64_t* cr0, uint64_t* cr2, uint64_t* cr3, uint64_t* cr4){
        uint64_t t0=0,t2=0,t3=0,t4=0; (void)t0; (void)t2; (void)t3; (void)t4;
        asm volatile("mov %%cr0, %0" : "=r"(t0));
        asm volatile("mov %%cr2, %0" : "=r"(t2));
        asm volatile("mov %%cr3, %0" : "=r"(t3));
        asm volatile("mov %%cr4, %0" : "=r"(t4));
        if (cr0) *cr0 = t0; if (cr2) *cr2 = t2; if (cr3) *cr3 = t3; if (cr4) *cr4 = t4;
}

/* Raw VGA-text trace written straight to 0xB8000. This bypasses the framebuffer
 * console entirely, so a fault in the fbcon path cannot hide the fault itself.
 * Visible as long as the legacy VGA plane is still enabled. */
static void vga_raw_line(const char *s)
{
        static unsigned row = 20;
        volatile uint16_t *vga = (volatile uint16_t *)0xB8000u;
        if (row > 24) row = 24;
        unsigned col = 0;
        for (; s[col] && col < 80; col++)
                vga[row * 80u + col] = (uint16_t)(0x4F00u | (uint8_t)s[col]);
        for (; col < 80; col++)
                vga[row * 80u + col] = (uint16_t)0x4F20u;
        row++;
}

static void vga_raw_hex(const char *tag, uint64_t v)
{
        static const char hx[] = "0123456789abcdef";
        char buf[48];
        unsigned i = 0;
        for (const char *p = tag; *p && i < 20; p++) buf[i++] = *p;
        buf[i++] = '0'; buf[i++] = 'x';
        for (int sh = 60; sh >= 0; sh -= 4) buf[i++] = hx[(v >> sh) & 0xFu];
        buf[i] = '\0';
        vga_raw_line(buf);
}

static void dump(const char* what, const char* who, cpu_registers_t* regs, uint64_t cr2, uint64_t err, bool user_mode){
        void (*logfn)(const char *fmt, ...) = user_mode ? klogprintf_logonly : klogprintf;

        /* Serial first: the console may itself fault (e.g. broken fbcon), which
           would otherwise prevent any diagnostic from being emitted. */
        qemu_debug_printf("Oops! %s in %s RIP=0x%llx err=0x%llx user=%d cr2=0x%llx\n",
                          what, who,
                          (unsigned long long)regs->rip,
                          (unsigned long long)regs->error_code,
                          user_mode ? 1 : 0,
                          (unsigned long long)cr2);
        qemu_debug_printf(" regs: RSP=0x%llx RBP=0x%llx RDI=0x%llx RSI=0x%llx RDX=0x%llx RCX=0x%llx RAX=0x%llx\n",
                          (unsigned long long)regs->rsp,
                          (unsigned long long)regs->rbp,
                          (unsigned long long)regs->rdi,
                          (unsigned long long)regs->rsi,
                          (unsigned long long)regs->rdx,
                          (unsigned long long)regs->rcx,
                          (unsigned long long)regs->rax);

        /* A recent guest Oops reported RIP inside (not at the start of) a
         * kernel instruction, so symbolize the live mapping and unwind the
         * interrupted kernel frame rather than trusting the ELF alone. */
        if (!user_mode) {
                extern uint64_t g_last_syscall_nr;
                mm_t *kernel_mm = mm_kernel();
                uint64_t code_pa = 0;
                klogprintf_logonly("kpf-frame: vector=%llu last-syscall=%llu",
                                   (unsigned long long)regs->interrupt_number,
                                   (unsigned long long)g_last_syscall_nr);
                qemu_debug_printf(" kpf-frame: vector=%llu last-syscall=%llu\n",
                                  (unsigned long long)regs->interrupt_number,
                                  (unsigned long long)g_last_syscall_nr);
                if (kernel_mm &&
                    mm_va_leaf_pa(kernel_mm, regs->rip, &code_pa) == 0 &&
                    code_pa + (regs->rip & 0xFFFu) < 0x100000000ULL - 16u) {
                        code_pa += regs->rip & 0xFFFu;
                        const volatile uint8_t *code =
                                (const volatile uint8_t *)(uintptr_t)code_pa;
                        static const char hex[] = "0123456789abcdef";
                        char bytes[48];
                        size_t at = 0;
                        for (unsigned i = 0; i < 16; i++) {
                                uint8_t byte = code[i];
                                bytes[at++] = hex[byte >> 4];
                                bytes[at++] = hex[byte & 0x0Fu];
                                if (i != 15)
                                        bytes[at++] = ' ';
                        }
                        bytes[at] = '\0';
                        klogprintf_logonly("kpf-code: va=0x%llx pa=0x%llx bytes=%s",
                                           (unsigned long long)regs->rip,
                                           (unsigned long long)code_pa, bytes);
                        qemu_debug_printf(" kpf-code: va=0x%llx pa=0x%llx bytes=",
                                          (unsigned long long)regs->rip,
                                          (unsigned long long)code_pa);
                        for (unsigned i = 0; i < 16; i++)
                                qemu_debug_printf("%02x%s", (unsigned)code[i],
                                                  i == 15 ? "\n" : " ");
                } else {
                        klogprintf_logonly("kpf-code: translation failed va=0x%llx",
                                           (unsigned long long)regs->rip);
                        qemu_debug_printf(" kpf-code: translation failed va=0x%llx\n",
                                          (unsigned long long)regs->rip);
                }
                uintptr_t frame = (uintptr_t)regs->rbp;
                for (unsigned depth = 0; depth < 5; depth++) {
                        uint64_t frame_pa = 0;
                        if (!kernel_mm || frame < 0x10000u || (frame & 7u) ||
                            frame > 0x100000000ULL - 16u ||
                            (frame & 0xFFFu) > 0xFF0u ||
                            mm_va_leaf_pa(kernel_mm, frame, &frame_pa) != 0 ||
                            frame_pa > 0x100000000ULL - 16u)
                                break;
                        frame_pa += frame & 0xFFFu;
                        const volatile uint64_t *words =
                                (const volatile uint64_t *)(uintptr_t)frame_pa;
                        uint64_t next = words[0];
                        uint64_t ret = words[1];
                        klogprintf_logonly("kpf-bt[%u]: rbp=0x%llx ret=0x%llx next=0x%llx",
                                           depth, (unsigned long long)frame,
                                           (unsigned long long)ret,
                                           (unsigned long long)next);
                        qemu_debug_printf(" kpf-bt[%u]: rbp=0x%llx ret=0x%llx next=0x%llx\n",
                                          depth, (unsigned long long)frame,
                                          (unsigned long long)ret,
                                          (unsigned long long)next);
                        if (next <= frame)
                                break;
                        frame = (uintptr_t)next;
                }
        }

        if (user_mode) {
                /* The kernel log ring retains this as one entry. Serial output
                 * from unrelated diagnostics may still interleave with it. */
                logfn("user-regs: rip=0x%llx rsp=0x%llx rbp=0x%llx rax=0x%llx "
                      "rbx=0x%llx rcx=0x%llx rdx=0x%llx rsi=0x%llx rdi=0x%llx "
                      "r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx r12=0x%llx "
                      "r13=0x%llx r14=0x%llx r15=0x%llx cr2=0x%llx err=0x%llx\n",
                      (unsigned long long)regs->rip,
                      (unsigned long long)regs->rsp,
                      (unsigned long long)regs->rbp,
                      (unsigned long long)regs->rax,
                      (unsigned long long)regs->rbx,
                      (unsigned long long)regs->rcx,
                      (unsigned long long)regs->rdx,
                      (unsigned long long)regs->rsi,
                      (unsigned long long)regs->rdi,
                      (unsigned long long)regs->r8,
                      (unsigned long long)regs->r9,
                      (unsigned long long)regs->r10,
                      (unsigned long long)regs->r11,
                      (unsigned long long)regs->r12,
                      (unsigned long long)regs->r13,
                      (unsigned long long)regs->r14,
                      (unsigned long long)regs->r15,
                      (unsigned long long)cr2,
                      (unsigned long long)err);
        }
        logfn("Oops! %s in %s at RIP=0x%llx err=0x%llx\n", what, who, (unsigned long long)regs->rip, (unsigned long long)regs->error_code);
        logfn("RIP: 0x%llx\n", (unsigned long long)regs->rip);
        logfn("RSP: 0x%llx\n", (unsigned long long)regs->rsp);
        logfn("RBP: 0x%llx\n", (unsigned long long)regs->rbp);
        logfn("RDI: 0x%llx\n", (unsigned long long)regs->rdi);
        logfn("RSI: 0x%llx\n", (unsigned long long)regs->rsi);
        logfn("RDX: 0x%llx\n", (unsigned long long)regs->rdx);
        logfn("RCX: 0x%llx\n", (unsigned long long)regs->rcx);
}

static inline uint64_t rdmsr_u64(uint32_t msr) {
        uint32_t lo=0, hi=0;
        asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
        return ((uint64_t)hi << 32) | lo;
}
static inline void wrmsr_u64(uint32_t msr, uint64_t v) {
        uint32_t lo = (uint32_t)(v & 0xFFFFFFFFu);
        uint32_t hi = (uint32_t)(v >> 32);
        asm volatile("wrmsr" :: "c"(msr), "a"(lo), "d"(hi));
}

static void ud_fault_handler(cpu_registers_t* regs) {
        /* Invalid Opcode (#UD).
           В ring3 перехватываем FSGSBASE инструкции (RDFSBASE/RDGSBASE/WRFSBASE/WRGSBASE),
           которые libc может использовать при наличии CPUID.FSGSBASE. Мы держим CR4.FSGSBASE
           выключенным ради совместимости (см. cpu/gdt.c), поэтому эти опкоды попадают сюда. */
        if ((regs->cs & 3) == 3) {
                const uint8_t *ip = (const uint8_t*)(uintptr_t)regs->rip;
                /* Encoding: F3 0F AE /r with reg field:
                   /0 RDFSBASE, /1 RDGSBASE, /2 WRFSBASE, /3 WRGSBASE */
                /* Match F3 0F AE /r sequence possibly preceded by optional REX prefix(es).
                   Some libc implementations emit a REX prefix before the F3 byte (e.g. 0x48 F3 0F AE ...).
                   Scan a few bytes for the canonical F3 0F AE pattern and emulate when found. */
                int found_off = -1;
                for (int off = 0; off <= 3; off++) {
                        if ((uintptr_t)ip + off + 3 < (uintptr_t)MMIO_IDENTITY_LIMIT &&
                            ip[off] == 0xF3 && ip[off + 1] == 0x0F && ip[off + 2] == 0xAE) {
                                found_off = off;
                                break;
                        }
                }
                if (found_off >= 0) {
                        uint8_t modrm = ip[found_off + 3];
                        uint8_t mod = (modrm >> 6) & 3;
                        uint8_t reg = (modrm >> 3) & 7;
                        uint8_t rm  = (modrm >> 0) & 7;
                        if (mod == 3 && reg <= 3) {
                                /* helpers to access GPR by index (rm) */
                                uint64_t *gpr = NULL;
                                switch (rm) {
                                        case 0: gpr = &regs->rax; break;
                                        case 1: gpr = &regs->rcx; break;
                                        case 2: gpr = &regs->rdx; break;
                                        case 3: gpr = &regs->rbx; break;
                                        case 4: gpr = &regs->rsp; break;
                                        case 5: gpr = &regs->rbp; break;
                                        case 6: gpr = &regs->rsi; break;
                                        case 7: gpr = &regs->rdi; break;
                                }

                                enum { MSR_FS_BASE = 0xC0000100u, MSR_GS_BASE = 0xC0000101u };

                                if (reg == 0 /* RDFSBASE */) {
                                        if (gpr) *gpr = rdmsr_u64(MSR_FS_BASE);
                                        regs->rip += (uint64_t)(found_off + 4);
                                        return;
                                } else if (reg == 1 /* RDGSBASE */) {
                                        if (gpr) *gpr = rdmsr_u64(MSR_GS_BASE);
                                        regs->rip += (uint64_t)(found_off + 4);
                                        return;
                                } else if (reg == 2 /* WRFSBASE */) {
                                        uint64_t new_fs = gpr ? *gpr : 0;
                                        uint64_t old_fs = rdmsr_u64(MSR_FS_BASE);
                                        uint64_t old_guard = 0;
                                        thread_t *ut = thread_current();
                                        if (!ut || ut->ring != 3)
                                                ut = thread_get_current_user();
                                        mm_t *umm = (ut && ut->mm && ut->mm != mm_kernel()) ? ut->mm : NULL;
                                        /*
                                         * Always read/write the canary via leaf PA when the
                                         * task has a private mm. Soft_OWNED leaves have
                                         * page!=VA; identity leaves have page==VA — both
                                         * must copy. Skipping the identity case left
                                         * old_guard=0 and skipped the store → stack smash
                                         * in static OpenRC helpers after WRFSBASE.
                                         */
                                        if (umm && old_fs + 0x30u < (uint64_t)MMIO_IDENTITY_LIMIT) {
                                                uint64_t leaf = 0;
                                                if (mm_va_leaf_pa(umm, old_fs + 0x28u, &leaf) == 0) {
                                                        uint64_t page = leaf & ~0xFFFULL;
                                                        uint64_t off = (old_fs + 0x28u) & 0xFFFULL;
                                                        const void *source = page < (uint64_t)MMIO_IDENTITY_LIMIT
                                                            ? (const void *)(uintptr_t)(page + off)
                                                            : frame_kva(page + off);
                                                        if (source && off <= 0xFF8ULL)
                                                                memcpy(&old_guard, source, sizeof(old_guard));
                                                } else if (old_fs + 0x30u < (uint64_t)MMIO_IDENTITY_LIMIT) {
                                                        old_guard = *(volatile uint64_t *)(uintptr_t)(old_fs + 0x28u);
                                                }
                                        } else if (old_fs + 0x30u < (uint64_t)MMIO_IDENTITY_LIMIT) {
                                                old_guard = *(volatile uint64_t *)(uintptr_t)(old_fs + 0x28u);
                                        } else if (0x30u < (uint64_t)MMIO_IDENTITY_LIMIT) {
                                                old_guard = *(volatile uint64_t *)(uintptr_t)0x28;
                                        }
                                        wrmsr_u64(MSR_FS_BASE, new_fs);
                                        if (ut)
                                                ut->user_fs_base = new_fs;
                                        /* Linux WRFSBASE only updates the MSR. Copy the old
                                         * canary only when the new TCB has none — never clobber
                                         * a glibc/ld.so value already written from AT_RANDOM. */
                                        if (new_fs + 0x30u < (uint64_t)MMIO_IDENTITY_LIMIT) {
                                                uint64_t existing = 0;
                                                if (umm) {
                                                        uint64_t leaf = 0;
                                                        if (mm_va_leaf_pa(umm, new_fs + 0x28u, &leaf) == 0) {
                                                                uint64_t page = leaf & ~0xFFFULL;
                                                                uint64_t off = (new_fs + 0x28u) & 0xFFFULL;
                                                                void *target = page < (uint64_t)MMIO_IDENTITY_LIMIT
                                                                    ? (void *)(uintptr_t)(page + off)
                                                                    : frame_kva(page + off);
                                                                if (target && off <= 0xFF8ULL) {
                                                                        memcpy(&existing, target, sizeof(existing));
                                                                        if (existing == 0) {
                                                                                if (page < (uint64_t)MMIO_IDENTITY_LIMIT)
                                                                                        memcpy(target, &old_guard, sizeof(old_guard));
                                                                                else
                                                                                        (void)mm_copy_to_user(umm,
                                                                                            ut && ut->mm_ptemplate
                                                                                                ? ut->mm_ptemplate : mm_kernel(),
                                                                                            new_fs + 0x28u, &old_guard,
                                                                                            sizeof(old_guard));
                                                                        }
                                                                }
                                                        } else {
                                                                existing = *(volatile uint64_t *)(uintptr_t)(new_fs + 0x28u);
                                                                if (existing == 0)
                                                                        *(volatile uint64_t *)(uintptr_t)(new_fs + 0x28u) = old_guard;
                                                        }
                                                } else {
                                                        existing = *(volatile uint64_t *)(uintptr_t)(new_fs + 0x28u);
                                                        if (existing == 0)
                                                                *(volatile uint64_t *)(uintptr_t)(new_fs + 0x28u) = old_guard;
                                                }
                                        }
                                        regs->rip += (uint64_t)(found_off + 4);
                                        return;
                                } else if (reg == 3 /* WRGSBASE */) {
                                        uint64_t new_gs = gpr ? *gpr : 0;
                                        wrmsr_u64(MSR_GS_BASE, new_gs);
                                        regs->rip += (uint64_t)(found_off + 4);
                                        return;
                                }
                        }
                }

                dump("invalid opcode", "user", regs, 0, 0, true);
                {
                    thread_t *t = thread_current();
                    klogprintf("user-sigill: tid=%llu name=%s rip=0x%llx rsp=0x%llx rbp=0x%llx rax=0x%llx\n",
                        (unsigned long long)(t ? t->tid : 0),
                        t && t->name[0] ? t->name : "(unknown)",
                        (unsigned long long)regs->rip,
                        (unsigned long long)regs->rsp,
                        (unsigned long long)regs->rbp,
                        (unsigned long long)regs->rax);
                }
#if defined(AXON_VTE_TRACE) && AXON_VTE_TRACE
                {
                    thread_t *t = thread_current();
                    if (t && strstr(t->name, "vte-pty-probe") &&
                        regs->rsp >= 0x200008ULL &&
                        regs->rsp + 32 < (uint64_t)MMIO_IDENTITY_LIMIT) {
                        const uint64_t *sp = (const uint64_t *)(uintptr_t)regs->rsp;
                        klogprintf("vte-ud-stack: tid=%llu sp[-1]=%llx sp[0]=%llx sp[1]=%llx sp[2]=%llx sp[3]=%llx\n",
                            (unsigned long long)t->tid,
                            (unsigned long long)sp[-1], (unsigned long long)sp[0],
                            (unsigned long long)sp[1], (unsigned long long)sp[2],
                            (unsigned long long)sp[3]);
                    }
                }
#endif
                /* Dump nearby code bytes to help diagnose user UD */
                {
                    uintptr_t rip = (uintptr_t)regs->rip;
                    const int BYTES = 32;
                    uintptr_t start = rip > BYTES ? rip - BYTES : rip;
                    if (start + BYTES*2 < (uintptr_t)MMIO_IDENTITY_LIMIT) {
                        klogprintf("user code dump around RIP=0x%llx:\n", (unsigned long long)rip);
                        const unsigned char *p = (const unsigned char*)(uintptr_t)start;
                        for (int i = 0; i < BYTES*2; i++) {
                            kprintf("%02x ", (unsigned int)p[i]);
                            if ((i & 0xF) == 0xF) kprintf("\n");
                        }
                        klogprintf("\n");
                    } else {
                        klogprintf("user code dump skipped (out of identity range)\n");
                    }
                }
                /* SIGILL — do not hang the CPU (was sti;hlt forever). */
                syscall_user_fatal_exit(4);
                return;
        }
        // Иначе — ядро: печатаем и стоп
        dump("invalid opcode", "kernel", regs, 0, 0, false);
        /* Dump nearby kernel code bytes and kernel syscall stack top to diagnose why UD happened */
        {
            uintptr_t rip = (uintptr_t)regs->rip;
            const int BYTES = 32;
            uintptr_t start = rip > BYTES ? rip - BYTES : rip;
            if (start + BYTES*2 < (uintptr_t)MMIO_IDENTITY_LIMIT) {
                qemu_debug_printf("kernel code dump around RIP=0x%llx:\n", (unsigned long long)rip);
                const unsigned char *p = (const unsigned char*)(uintptr_t)start;
                for (int i = 0; i < BYTES*2; i++) {
                        qemu_debug_printf("%02x ", (unsigned int)p[i]);
                    if ((i & 0xF) == 0xF) klogprintf("\n");
                }
                qemu_debug_printf("\n");
            } else {
                qemu_debug_printf("kernel code dump skipped (out of identity range)\n");
            }
        }
        {
            uint64_t syscall_kernel_rsp0 = syscall_kernel_stack_top();
            if ((uintptr_t)syscall_kernel_rsp0 != 0 && (uintptr_t)syscall_kernel_rsp0 + 8*16 < (uintptr_t)MMIO_IDENTITY_LIMIT) {
                qemu_debug_printf("syscall_kernel_rsp0=0x%llx\n", (unsigned long long)syscall_kernel_rsp0);
                uint64_t *stk = (uint64_t*)(uintptr_t)syscall_kernel_rsp0;
                qemu_debug_printf("kernel syscall stack top qwords:\n");
                for (int i = 0; i < 16; i++) {
                        qemu_debug_printf("[%2d] 0x%016llx\n", i, (unsigned long long)stk[i]);
                }
                qemu_debug_printf("saved RIP slot (offset +104) = 0x%016llx\n", (unsigned long long)stk[13]);
            } else {
                qemu_debug_printf("syscall_kernel_rsp0 not set or out of range\n");
            }
        }
        char choice;
        for (;;) {
            kprint("Reboot? [Y/N]: ");
            choice = kgetc();
            if (choice == 'Y' | choice == 'y') reboot_system(); 
            if (choice == 'N' | choice == 'n') break;
        }        
        kprint("Halt.");
        for(;;){ asm volatile("sti; hlt":::"memory"); }
}

static void debug_fault_handler(cpu_registers_t *regs) {
        /* Temporary single-step probe for the glibc _Fork child return path. */
        regs->rflags &= ~0x100ULL;
        if ((regs->cs & 3) == 3 && syscall_pipe_watch_active) {
                static int steps_left = 12;
                if (steps_left > 0) {
                        steps_left--;
                        devel_printf("user-step: rip=0x%llx rsp=0x%llx rax=0x%llx "
                                "rdx=0x%llx rflags=0x%llx\n",
                                (unsigned long long)regs->rip,
                                (unsigned long long)regs->rsp,
                                (unsigned long long)regs->rax,
                                (unsigned long long)regs->rdx,
                                (unsigned long long)regs->rflags);
                        if (steps_left > 0)
                                regs->rflags |= 0x100ULL;
                }
        }
}

// Handle Divide-by-zero (INT 0). For user faults: kill process and return to idle;
// for kernel faults: print diagnostics and halt.
static void div_zero_handler(cpu_registers_t* regs) {
        qemu_debug_printf("[div0] divide by zero at RIP=0x%llx err=0x%llx\n", (unsigned long long)regs->rip, (unsigned long long)regs->error_code);
        // If fault originated from user mode, terminate the user process safely
        if ((regs->cs & 3) == 3) {
                dump("divide by zero", "user", regs, 0, regs->error_code, true);
                // leave CPU in idle loop to avoid returning into faulty user code
                for(;;){ asm volatile("sti; hlt" ::: "memory"); }
        }
        // Kernel fault: print and halt
        dump("divide by zero", "kernel", regs, 0, regs->error_code, false);
        for(;;){ asm volatile("sti; hlt" ::: "memory"); }
}

static int fault_try_user_stack_page(uint64_t cr2, uint64_t err) {
        thread_t *t = thread_current();
        if (!t || t->ring != 3) {
                t = thread_get_current_user();
                if (!t) return 0;
        }
        uintptr_t a = (uintptr_t)cr2;
        if (a < 0x200000u || a >= (uintptr_t)MMIO_IDENTITY_LIMIT)
                return 0;
        if (t->user_stack_base == 0 || t->user_stack_limit <= t->user_stack_base)
                return 0;
        /* Include TLS slot immediately below the stack. */
        uintptr_t lo = (uintptr_t)t->user_stack_base;
        if (lo > (uintptr_t)USER_TLS_SIZE)
                lo -= (uintptr_t)USER_TLS_SIZE;
        /* One-page SIMD overrun past the mapped top; not the old +128MiB
         * window that could demand-zero into the kernel heap identity. */
        uintptr_t hi = (uintptr_t)t->user_stack_limit + 0x10000u;
        if (hi > (uintptr_t)MMIO_IDENTITY_LIMIT)
                hi = (uintptr_t)MMIO_IDENTITY_LIMIT;
        if (a < lo || a >= hi)
                return 0;
        /* A clone3/posix_spawn stack is an ordinary mmap, often adjacent to
         * shared libraries. The legacy two-megabyte TLS allowance below it
         * can overlap a lazy file mapping. Such faults must reach filemap,
         * not be satisfied with an anonymous zero page. */
        if (user_vma_is_lazy_file_page_for(t, a))
                return 0;
        /* Linux expand_stack: only !present holes. A present user/read fault
         * (err=0x5, typically U=0 leftover) used to allocate a fresh zero page
         * over live stack — wiping the return address so RET #GP(0)s on a
         * non-canonical leftover (sqv/libgmp __gmpn_sbpi1_div_qr). */
        if (err & 1u)
                return 0;
        if (!t->mm)
                return 0;
        uint64_t page = (uint64_t)a & ~0xFFFULL;
        {
                uint64_t leaf = 0;
                if (mm_va_leaf_pa(t->mm, page, &leaf) == 0) {
                        invlpg((void *)(uintptr_t)page);
                        return 1;
                }
        }
        /*
         * Linux MAP_GROWSDOWN / demand-zero: install a private zero page.
         * Never identity-map into the kernel heap arena.
         */
        mm_t *share = t->mm_ptemplate ? t->mm_ptemplate : mm_kernel();
        if (mm_make_private_range_noyield(t->mm, page, page + 0x1000ULL, 0, share) != 0)
                return 0;
        return 1;
}

/* Identity-map pages often start supervisor-only. User touch of present U=0
 * in the low identity window is fixed by setting PG_US.
 * Ceiling is well past USER_STACK_TOP: AVX copies have hit TOP, TOP+2MiB
 * (0x40200000), and will keep walking upward. */
static int fault_try_user_identity_us(uint64_t cr2, uint64_t err) {
        if ((err & 1u) == 0)
                return 0; /* not present — different path */
        uintptr_t a = (uintptr_t)cr2;
        /* An instruction fetch may only be repaired inside an executable
         * VMA. Mere coverage is insufficient: this path also receives NX
         * protection faults on legitimate, present anonymous JIT pages. */
        if (err & 0x10u) {
                thread_t *t = thread_current();
                uintptr_t start = 0, end = 0;
                int prot = 0;
                if (!t || t->ring != 3)
                        t = thread_get_current_user();
                if (!t)
                        return 0;
                if (user_vma_lookup_after(t, a, &start, &end, NULL, &prot,
                                          NULL, NULL) != 0 ||
                    a < start || a >= end || !(prot & 4)) {
                        return 0;
                }
        }
        /* Soft-fix U=0 for any user data access in the low identity window.
         * Previous fixed ceilings (TOP, TOP+2MiB, TOP+128MiB) were exactly hit
         * by AVX overruns (CR2=0x40000000/0x40200000/0x48000000). */
        if (a < 0x200000u || a >= 0x80000000ULL)
                return 0;
        if (a >= (uintptr_t)MMIO_IDENTITY_LIMIT)
                return 0;
        /* Present + user-mode access (err bit2). Ignore pure write-protect COW. */
        if ((err & 4u) == 0)
                return 0;
        if (err & 2u)
                return 0; /* write to present: may be COW */
        /*
         * Present identity leftover on a lazy file VMA is not file bytes.
         * Copy-privatizing it intern'd zeros as LC_COLLATE (glibc fnmatch
         * #GP rdi=0x11). Linux filemap_fault fills from the inode.
         * filemap handlers below only run for !present, so do it here.
         */
        if (fault_try_mmap_lazy_anon(cr2))
                return 1;
        {
                thread_t *ft = thread_current();
                if (!ft || ft->ring != 3)
                        ft = thread_get_current_user();
                if (ft && user_vma_is_lazy_file_page_for(ft, a))
                        return 0;
        }
        /*
         * Private mm: stamping PG_US on a live identity leaf keeps sharing phys
         * with the vfork parent. Copy-privatize the fault page first (preserve
         * content — never blank; that is do_brk_flags only).
         */
        {
                thread_t *t = thread_current();
                if (!t || t->ring != 3)
                        t = thread_get_current_user();
                mm_t *k = mm_kernel();
                if (t && t->mm && k && t->mm->pml4 && k->pml4 &&
                    t->mm->pml4 != k->pml4) {
                        uint64_t lo = (uint64_t)a & ~0xFFFULL;
                        if (mm_privatize_identity_range(t->mm, lo, lo + 0x1000ULL) != 0)
                                return 0;
                        return 1;
                }
        }
        uintptr_t page = a & ~((uintptr_t)PAGE_SIZE_2M - 1);
        if (user_map_mark_identity_2m((uint64_t)page, (uint64_t)(page + PAGE_SIZE_2M)) != 0)
                return 0;
        return 1;
}

static int fault_try_fix_ldso_kernel_phdr(cpu_registers_t *regs, uint64_t cr2) {
        if (!regs) return 0;
        if (regs->rip < 0x02007000ULL || regs->rip >= 0x02007800ULL)
                return 0;
        uint64_t lm_addr = regs->r13;
        if (lm_addr < 0x200000ULL || lm_addr + 0x340ULL >= (uint64_t)MMIO_IDENTITY_LIMIT)
                return 0;
        uint64_t *lm = (uint64_t *)(uintptr_t)lm_addr;
        uint64_t l_addr = lm[0];
        uint64_t *phdr_slot = (uint64_t *)(uintptr_t)(lm_addr + 0x2c0ULL);
        uint16_t *phnum_slot = (uint16_t *)(uintptr_t)(lm_addr + 0x2d0ULL);
        uint64_t old_phdr = *phdr_slot;
        uint16_t phnum = *phnum_slot;
        if (l_addr < 0x200000ULL || l_addr + 0x1000ULL >= (uint64_t)MMIO_IDENTITY_LIMIT)
                return 0;
        if (old_phdr >= (uint64_t)MMIO_IDENTITY_LIMIT)
                return 0;

        uint64_t fixed_phdr = l_addr + 0x40ULL; /* ELF64 e_phoff is normally 0x40 for glibc DSOs. */
        uint16_t e_phnum = phnum;
        const unsigned char *eh = (const unsigned char *)(uintptr_t)l_addr;
        if (eh[0] == 0x7f && eh[1] == 'E' && eh[2] == 'L' && eh[3] == 'F') {
                uint64_t e_phoff = *(const uint64_t *)(uintptr_t)(l_addr + 0x20ULL);
                uint16_t e_phentsize = *(const uint16_t *)(uintptr_t)(l_addr + 0x36ULL);
                uint16_t hdr_phnum = *(const uint16_t *)(uintptr_t)(l_addr + 0x38ULL);
                if (e_phoff != 0 && e_phoff <= 0x10000ULL && e_phentsize == 56 && hdr_phnum != 0) {
                        fixed_phdr = l_addr + e_phoff;
                        e_phnum = hdr_phnum;
                }
        }
        if (e_phnum == 0 || e_phnum > 64)
                e_phnum = 16;
        if (phnum == 0 || phnum > e_phnum)
                phnum = e_phnum;
        if (fixed_phdr + (uint64_t)phnum * 56ULL >= (uint64_t)MMIO_IDENTITY_LIMIT)
                return 0;
        *phdr_slot = fixed_phdr;
        *phnum_slot = phnum;
        if (regs->rbx >= old_phdr && regs->rbx <= old_phdr + (uint64_t)e_phnum * 56ULL)
                regs->rbx = fixed_phdr + (regs->rbx - old_phdr);
        klogprintf("ldso-phdr-fix: lm=0x%llx l_addr=0x%llx old=0x%llx new=0x%llx phnum=%u cr2=0x%llx\n",
                (unsigned long long)lm_addr,
                (unsigned long long)l_addr,
                (unsigned long long)old_phdr,
                (unsigned long long)fixed_phdr,
                (unsigned)phnum,
                (unsigned long long)cr2);
        return 1;
}

static void pfdbg(const char *tag, uint64_t cr2, uint64_t err) {
         static int pfdbg_left = 200;
         if (pfdbg_left <= 0)
                 return;
         if (cr2 < 0x10000000ULL || cr2 >= 0x12000000ULL)
                 return;
         pfdbg_left--;
         thread_t *pt = thread_current();
         klogprintf_logonly("pfdbg[%s] cr2=0x%llx err=0x%llx tid=%lu name=%s\n",
                 tag, (unsigned long long)cr2, (unsigned long long)err,
                 (unsigned long)thread_current()->linux_tgid,
                 (pt && pt->name[0]) ? pt->name : "?");
}

static void page_fault_handler(cpu_registers_t* regs) {
         uint64_t cr2;
         asm volatile("mov %%cr2, %0" : "=r"(cr2));
         int user = (regs->cs & 3) == 3;
         boot_brk_fault(user ? 0xE2 : 0xE1);
         if (user) pfdbg("enter", cr2, regs->error_code);
         if (!user) {
                vga_raw_hex("KPF cr2=", cr2);
                vga_raw_hex("KPF rip=", regs->rip);
                vga_raw_hex("KPF err=", regs->error_code);
        }
        if (user && syscall_pipe_watch_active) {
                static int pf_all_left = 24;
                if (pf_all_left-- > 0)
                        devel_printf("user-pf-any: tid=%d va=0x%llx rip=0x%llx err=0x%llx cr3=0x%llx\n",
                                thread_current() ? (int)(thread_current()->tid
                                    ? thread_current()->tid : 1) : -1,
                                (unsigned long long)cr2,
                                (unsigned long long)regs->rip,
                                (unsigned long long)regs->error_code,
                                (unsigned long long)paging_read_cr3());
        }
        if (user && (regs->error_code & 0x10u) && vsyscall_try_emulate(regs))
                return;
        if (user && (regs->error_code & 1u) && fault_try_fix_ldso_kernel_phdr(regs, cr2))
                return;
        if (user && fault_try_user_stack_page(cr2, regs->error_code))
                return;
        if (user && fault_try_user_identity_us(cr2, regs->error_code))
                return;
        /* fork COW / do_wp_page: present write-protect before any demand-fill. */
        if (user && (regs->error_code & 0x7u) == 0x7u) {
                extern thread_t *thread_current(void);
                extern thread_t *thread_get_current_user(void);
                thread_t *ut = thread_current();
                if (!ut || ut->ring != 3) ut = thread_get_current_user();
                if (ut && ut->mm && ut->mm != mm_kernel()) {
                        mm_t *share = ut->mm_ptemplate ? ut->mm_ptemplate : mm_kernel();
                        if (syscall_pipe_watch_active) {
                                static int cow_enter_left = 16;
                                if (cow_enter_left-- > 0)
                                        devel_printf("cow-enter: tid=%llu va=0x%llx rip=0x%llx cr3=0x%llx tmpl=%d\n",
                                                (unsigned long long)(ut->tid ? ut->tid : 1),
                                                (unsigned long long)cr2,
                                                (unsigned long long)regs->rip,
                                                (unsigned long long)paging_read_cr3(),
                                                ut->mm_ptemplate ? 1 : 0);
                        }
                        int cow_rc = mm_cow_fault_page(ut->mm, cr2, share);
                        /* Detect silent infinite COW: same CR2 succeeding forever
                         * (bad PTE/CR3) freezes openrc after set_robust_list with
                         * no further syscall logs once the print budget is gone. */
                        {
                                static uint64_t storm_cr2;
                                static int storm_count;
                                static int storm_tid;
                                int tid = (int)(ut->tid ? ut->tid : 1);
                                if (cow_rc == 0 && (uint64_t)cr2 == storm_cr2 && tid == storm_tid)
                                        storm_count++;
                                else {
                                        storm_cr2 = (uint64_t)cr2;
                                        storm_tid = tid;
                                        storm_count = (cow_rc == 0) ? 1 : 0;
                                }
                                if (storm_count >= 8) {
                                        devel_printf("cow-storm: tid=%d name=%s va=0x%llx rip=0x%llx rc=%d n=%d — force private\n",
                                                tid,
                                                ut->name[0] ? ut->name : "?",
                                                (unsigned long long)cr2,
                                                (unsigned long long)regs->rip, cow_rc, storm_count);
                                        (void)mm_make_private_range_noyield(ut->mm, cr2 & ~0xFFFULL,
                                                (cr2 & ~0xFFFULL) + 0x1000ULL, 1, share);
                                        storm_count = 0;
                                        return;
                                }
                        }
                        {
                                static int boot_cow_left = 24;
                                if (boot_cow_left-- > 0)
                                        devel_printf("cow-fault: tid=%llu name=%s va=0x%llx rip=0x%llx rc=%d\n",
                                                (unsigned long long)(ut->tid ? ut->tid : 1),
                                                ut->name[0] ? ut->name : "?",
                                                (unsigned long long)cr2,
                                                (unsigned long long)regs->rip,
                                                cow_rc);
                        }
                        if (cow_rc == 0)
                                return;
                        /*
                         * Linux do_wp_page: present write on a private writable
                         * VMA/brk that is not Soft_COW (stale identity leaf,
                         * demoted US, or Soft_COW without Soft_OWNED that the
                         * strict path rejected). RELRO keeps prot without WRITE.
                         */
                        {
                                uint64_t tid = ut->tid ? ut->tid : 1;
                                int brk_wr = 0;
                                uintptr_t brk_base = ut->mm->brk_base ?
                                    ut->mm->brk_base : ut->user_brk_base;
                                uintptr_t brk_cur = ut->mm->brk_current ?
                                    ut->mm->brk_current : ut->user_brk_cur;
                                if (brk_base != 0 && (uintptr_t)cr2 >= brk_base &&
                                    (uintptr_t)cr2 < brk_cur)
                                        brk_wr = 1;
                                /* MAP_SHARED file: leftover identity is not the
                                 * page-cache frame. Install it instead of skipping
                                 * do_wp_page and livelocking postgres --boot.
                                 * mm-scoped SHM is authoritative for children: a
                                 * postmaster child inherits main-shm as an mm-only
                                 * VMA entry, so g_user_vmas[tid] alone misses it. */
                                {
                                        int shm_hit =
                                                user_vma_is_shared_page(tid, (uintptr_t)cr2) ||
                                                (ut->mm &&
                                                 user_vma_is_shared_page_mm(ut->mm, (uintptr_t)cr2));
                                        if (shm_hit && fault_try_mmap_lazy_anon(cr2))
                                                return;
                                }
                                pfdbg("cow-wp", cr2, regs->error_code);
                                if (!user_vma_is_shared_page(tid, (uintptr_t)cr2) &&
                                    !(ut->mm &&
                                      user_vma_is_shared_page_mm(ut->mm, (uintptr_t)cr2)) &&
                                    (brk_wr || user_vma_allows_write(ut, (uintptr_t)cr2)) &&
                                    mm_wp_fault_writable(ut->mm, cr2, share) == 0)
                                        return;
                        }
                }
        }
        /* Demand-fill only for !present (after do_wp_page above). */
        if (user && (regs->error_code & 1u) == 0u && fault_try_mmap_lazy_anon(cr2))
                return;
        pfdbg("demand", cr2, regs->error_code);
        if (user && fault_try_user_vma_nonpresent(cr2, regs->error_code))
                return;
        pfdbg("fallback", cr2, regs->error_code);
        if (user && fault_try_grow_user_heap(cr2)) return;
        /* Never widen a low-address fault to a user-accessible 2 MiB
         * identity mapping: that also grants access to the NULL page and
         * unrelated physical memory. Mapped pages must be handled above. */
        /* Any other user fault: always visible (budget-limited). */
        if (user) {
                extern thread_t *thread_current(void);
                extern thread_t *thread_get_current_user(void);
                thread_t *ut = thread_current();
                if (!ut || ut->ring != 3) ut = thread_get_current_user();
                if (ut) {
                        static int boot_pf_left = 48;
                        if (boot_pf_left-- > 0)
                                devel_printf("user-pf: tid=%llu name=%s va=0x%llx rip=0x%llx err=0x%llx fs=0x%llx\n",
                                        (unsigned long long)(ut->tid ? ut->tid : 1),
                                        ut->name[0] ? ut->name : "?",
                                        (unsigned long long)cr2,
                                        (unsigned long long)regs->rip,
                                        (unsigned long long)regs->error_code,
                                        (unsigned long long)ut->user_fs_base);
                }
        }
        if (!user) {
            /*
             * Linux handle_mm_fault from kernel uaccess: a syscall memcpy into a
             * valid user VMA (lazy anon / file) must demand-fill, not Oops.
             * ldconfig mmap(MAP_SHARED) at USER_MMAP_BASE used to hit this when
             * populate still wrote the user VA with kernel memcpy.
             */
            if ((regs->error_code & 1u) == 0u &&
                cr2 >= 0x200000ULL && cr2 < (uint64_t)USER_STACK_TOP) {
                if (fault_try_mmap_lazy_anon(cr2))
                    return;
                if (fault_try_user_vma_nonpresent(cr2, regs->error_code))
                    return;
            }
            /*
             * Kernel uaccess store onto a fork-COW user page (e.g. rt_sigaction
             * writing oldact on the child's still-shared stack). Break COW and
             * retry the faulting instruction; aborting uaccess alone left openrc
             * wedged mid-sigaction after fork-eager-cow reported pages=0.
             */
            {
                extern thread_t *thread_current(void);
                extern thread_t *thread_get_current_user(void);
                thread_t *ut = thread_current();
                if (!ut || ut->ring != 3)
                    ut = thread_get_current_user();
                if (ut && ut->uaccess_active && ut->mm && ut->mm != mm_kernel() &&
                    (uintptr_t)cr2 >= ut->uaccess_begin &&
                    (uintptr_t)cr2 < ut->uaccess_end) {
                    static int kcow_retries;
                    mm_t *share = ut->mm_ptemplate ? ut->mm_ptemplate : mm_kernel();
                    if (mm_cow_fault_page(ut->mm, cr2, share) == 0) {
                        if (++kcow_retries < 16)
                            return;
                        kcow_retries = 0;
                        devel_printf("kcow-storm: tid=%llu va=0x%llx — abort uaccess\n",
                                (unsigned long long)(ut->tid ? ut->tid : 1),
                                (unsigned long long)cr2);
                    } else {
                        kcow_retries = 0;
                    }
                }
            }
            uint64_t resume_rip = 0;
            if (syscall_try_handle_uaccess_fault(cr2, &resume_rip)) {
                regs->rip = resume_rip;
                return;
            }
        }
        dump("page fault", user ? "user" : "kernel", regs, cr2, regs->error_code, user);
        /* If the fault happened inside libc memset/memmove, print caller return RIPs.
           We repeatedly see crashes at RIP=0x158c94 (payload memset byte-store). */
        if (!user) {
            uint64_t rip = regs->rip;
            /* Skip CR2-driven dumps when CR2 itself is non-identity — walking
             * frames after a bad pointer often nests another #PF (e.g. 0x100000000). */
            int want_bt = 0;
            if (rip >= 0x158c40ULL && rip < 0x159000ULL) want_bt = 1; /* libc/string area */
            if (want_bt) {
                uint64_t rbp = regs->rbp;
                klogprintf("pf: in libc/string area, rbp=0x%llx\n", (unsigned long long)rbp);
                qemu_debug_printf("pf: in libc/string area, rbp=0x%llx\n", (unsigned long long)rbp);

                for (int depth = 0; depth < 6; depth++) {
                    if (rbp == 0) break;
                    if (rbp < 0x1000ULL || rbp + 16 > (uint64_t)MMIO_IDENTITY_LIMIT) break;
                    uint64_t next_rbp = *(uint64_t*)(uintptr_t)(rbp + 0);
                    uint64_t ret_rip  = *(uint64_t*)(uintptr_t)(rbp + 8);
                    klogprintf("pf: bt[%d] rbp=0x%llx ret=0x%llx next_rbp=0x%llx\n",
                               depth,
                               (unsigned long long)rbp,
                               (unsigned long long)ret_rip,
                               (unsigned long long)next_rbp);
                    qemu_debug_printf("pf: bt[%d] rbp=0x%llx ret=0x%llx next_rbp=0x%llx\n",
                                      depth,
                                      (unsigned long long)rbp,
                                      (unsigned long long)ret_rip,
                                      (unsigned long long)next_rbp);
                    if (next_rbp <= rbp) break;
                    rbp = next_rbp;
                }
            }
        }
        // Read MSR_FS_BASE to help diagnose faults caused by missing TLS base
        uint64_t fsbase_lo = 0, fsbase_hi = 0;
        asm volatile("rdmsr" : "=a"(fsbase_lo), "=d"(fsbase_hi) : "c"(0xC0000100u));
        uint64_t fsbase = ((uint64_t)fsbase_hi << 32) | fsbase_lo;
        
        klogprintf("page fault MSR_FS_BASE=0x%016llx\n", (unsigned long long)fsbase);
        klogprintf("page fault details: CR2=0x%llx err=0x%llx user=%d\n", (unsigned long long)cr2, (unsigned long long)regs->error_code, user);

        qemu_debug_printf("page fault: MSR_FS_BASE=0x%016llx CR2=0x%llx err=0x%llx user=%d\n",
                          (unsigned long long)fsbase,
                          (unsigned long long)cr2,
                          (unsigned long long)regs->error_code,
                          user ? 1 : 0);
        /* Additional diagnostics to help pinpoint cause in user mode */
        if (user) {
            thread_t *pf_thread = thread_current();
            if (!pf_thread || pf_thread->ring != 3)
                pf_thread = thread_get_current_user();
            klogprintf("user-pf-regs: rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx "
                       "rsi=0x%llx rdi=0x%llx rbp=0x%llx r8=0x%llx r9=0x%llx "
                       "r10=0x%llx r11=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx\n",
                       (unsigned long long)regs->rax, (unsigned long long)regs->rbx,
                       (unsigned long long)regs->rcx, (unsigned long long)regs->rdx,
                       (unsigned long long)regs->rsi, (unsigned long long)regs->rdi,
                       (unsigned long long)regs->rbp, (unsigned long long)regs->r8,
                       (unsigned long long)regs->r9, (unsigned long long)regs->r10,
                       (unsigned long long)regs->r11, (unsigned long long)regs->r12,
                       (unsigned long long)regs->r13, (unsigned long long)regs->r14,
                       (unsigned long long)regs->r15);
            /* RIP is a userspace VA; translate it through the faulting process's
             * page tables before reading instruction bytes. The kernel's
             * identity map at the same numeric VA can contain unrelated zeroes. */
            if ((regs->error_code & 0x11u) == 0x10u &&
                ((regs->rip ^ cr2) & ~0xFFFULL) == 0) {
                /* Instruction fetch from an unmapped page: dereferencing RIP
                 * here faults again in the exception handler (VMware #DF). */
                klogprintf("code @ RIP: (instruction page not present)\n");
            } else {
                uint64_t code_pa = 0;
                if (pf_thread && pf_thread->mm &&
                    mm_va_leaf_pa(pf_thread->mm, regs->rip, &code_pa) == 0 &&
                    code_pa < (uint64_t)MMIO_IDENTITY_LIMIT &&
                    (regs->rip & 0xFFFULL) <= 0xFF8u &&
                    code_pa + (regs->rip & 0xFFFULL) + 8u <=
                        (uint64_t)MMIO_IDENTITY_LIMIT) {
                        const volatile unsigned char *code =
                            (const volatile unsigned char *)(uintptr_t)
                                (code_pa + (regs->rip & 0xFFFULL));
                        klogprintf("user-pf-code: va=0x%llx pa=0x%llx bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                            (unsigned long long)regs->rip,
                            (unsigned long long)(code_pa + (regs->rip & 0xFFFULL)),
                            (unsigned)code[0], (unsigned)code[1],
                            (unsigned)code[2], (unsigned)code[3],
                            (unsigned)code[4], (unsigned)code[5],
                            (unsigned)code[6], (unsigned)code[7]);
                } else {
                    klogprintf("code @ RIP: no user mapping for va=0x%llx\n",
                               (unsigned long long)regs->rip);
                }
            }
            /* Read stack through this process's translation and put the words
             * in klog (kprintf-only bytes disappear from `dmesg`). */
            {
                uint64_t stack_pa = 0;
                if (pf_thread && pf_thread->mm &&
                    mm_va_leaf_pa(pf_thread->mm, regs->rsp, &stack_pa) == 0 &&
                    (regs->rsp & 0xFFFULL) <= 0xFC0u) {
                    uint64_t stack_addr = stack_pa + (regs->rsp & 0xFFFULL);
                    if (stack_addr + 64u <= (uint64_t)MMIO_IDENTITY_LIMIT) {
                        const volatile uint64_t *stk =
                            (const volatile uint64_t *)(uintptr_t)stack_addr;
                        klogprintf("user-pf-stack: %llx %llx %llx %llx %llx %llx %llx %llx\n",
                            (unsigned long long)stk[0], (unsigned long long)stk[1],
                            (unsigned long long)stk[2], (unsigned long long)stk[3],
                            (unsigned long long)stk[4], (unsigned long long)stk[5],
                            (unsigned long long)stk[6], (unsigned long long)stk[7]);
                    }
                } else {
                    klogprintf("user-pf-stack: no translation for rsp=0x%llx\n",
                        (unsigned long long)regs->rsp);
                }
            }
            if ((uintptr_t)regs->rsp >= (uintptr_t)MMIO_IDENTITY_LIMIT) {
                klogprintf("stack @ RSP: (outside identity map)\n");
            }
            if (regs->rip >= 0x02007000ULL && regs->rip < 0x02007800ULL) {
                klogprintf("ldso-phdr-walk: rbx=0x%llx r13=0x%llx rax=0x%llx rdx=0x%llx\n",
                    (unsigned long long)regs->rbx,
                    (unsigned long long)regs->r13,
                    (unsigned long long)regs->rax,
                    (unsigned long long)regs->rdx);
                if (regs->r13 >= 0x200000ULL && regs->r13 + 0x2d8ULL < (uint64_t)MMIO_IDENTITY_LIMIT) {
                    const uint64_t *lm = (const uint64_t *)(uintptr_t)regs->r13;
                    klogprintf("ldso-linkmap: l_addr=0x%llx l_name=0x%llx l_ld=0x%llx l_next=0x%llx l_prev=0x%llx\n",
                        (unsigned long long)lm[0],
                        (unsigned long long)lm[1],
                        (unsigned long long)lm[2],
                        (unsigned long long)lm[3],
                        (unsigned long long)lm[4]);
                    klogprintf("ldso-linkmap: phdr@+0x2c0=0x%llx phnum@+0x2d0=0x%llx flags@+0x338=0x%llx\n",
                        (unsigned long long)*(const uint64_t *)(uintptr_t)(regs->r13 + 0x2c0ULL),
                        (unsigned long long)*(const uint64_t *)(uintptr_t)(regs->r13 + 0x2d0ULL),
                        (unsigned long long)*(const uint64_t *)(uintptr_t)(regs->r13 + 0x338ULL));
                } else {
                    klogprintf("ldso-linkmap: r13 outside readable identity range\n");
                }
            }
            if (user && regs->rip >= 0x2200000ULL && regs->rip < 0x2300000ULL &&
                (uintptr_t)regs->rip < (uintptr_t)MMIO_IDENTITY_LIMIT) {
                const unsigned char *code = (const unsigned char *)(uintptr_t)regs->rip;
                const unsigned char *base = (const unsigned char *)(uintptr_t)0x2220000ULL;
                klogprintf("libc-pf: rip=0x%llx rip_bytes=", (unsigned long long)regs->rip);
                for (int i = 0; i < 16; i++) kprintf("%02x ", (unsigned)code[i]);
                kprintf(" base@0x2220000=");
                for (int i = 0; i < 16; i++) kprintf("%02x ", (unsigned)base[i]);
                kprintf("\n");
            }
            /* dump page table entries for CR2 */
            {
                uint64_t v = (uint64_t)cr2;
                uint64_t cr3 = paging_read_cr3();
                klogprintf("ptes for CR2 (v=0x%llx): CR3=0x%llx\n", (unsigned long long)v, (unsigned long long)cr3);
                uint64_t *l4 = (uint64_t*)(uintptr_t)(cr3 & ~0xFFFULL);
                if (!l4) {
                    klogprintf("ptes for CR2: no active l4\n");
                    goto pte_dump_done;
                }
                int l4i = (v >> 39) & 0x1FF;
                int l3i = (v >> 30) & 0x1FF;
                int l2i = (v >> 21) & 0x1FF;
                int l1i = (v >> 12) & 0x1FF;
                klogprintf("ptes: l4[%d]=0x%016llx\n", l4i, (unsigned long long)l4[l4i]);
                if (l4[l4i] & PG_PRESENT) {
                    uint64_t *l3 = (uint64_t*)(uintptr_t)(l4[l4i] & PG_ADDR_MASK);
                    klogprintf("ptes: l3[%d]=0x%016llx\n", l3i, (unsigned long long)l3[l3i]);
                    if (l3[l3i] & PG_PRESENT) {
                        uint64_t l3e = l3[l3i];
                        if (l3e & PG_PS_2M) {
                            klogprintf("ptes: 1GiB/2MiB large at L3\n");
                        } else {
                            uint64_t l2_phys = l3e & PG_ADDR_MASK;
                            uint64_t *l2 = (uint64_t*)(uintptr_t)l2_phys;
                            uint64_t l2e = l2[l2i];
                            klogprintf("ptes: l2_phys=0x%llx l2[%d]=0x%016llx P=%d U=%d\n",
                                (unsigned long long)l2_phys, l2i, (unsigned long long)l2e,
                                (int)(!!(l2e & 1)), (int)(!!(l2e & 4)));
                            if (l2e & PG_PRESENT) {
                                if (l2e & PG_PS_2M) {
                                    klogprintf("ptes: 2MiB large at L2\n");
                                } else {
                                    uint64_t *l1 = (uint64_t*)(uintptr_t)(l2e & PG_ADDR_MASK);
                                    klogprintf("ptes: l1[%d]=0x%016llx\n", l1i, (unsigned long long)l1[l1i]);
                                }
                            }
                        }
                    }
                }
            }
pte_dump_done:
            /* show syscall_kernel_rsp0 if set */
            {
                uint64_t syscall_kernel_rsp0 = syscall_kernel_stack_top();
                if ((uintptr_t)syscall_kernel_rsp0 != 0 && (uintptr_t)syscall_kernel_rsp0 + 8*16 < (uintptr_t)MMIO_IDENTITY_LIMIT) {
                    klogprintf("syscall_kernel_rsp0=0x%llx\n", (unsigned long long)syscall_kernel_rsp0);
                } else {
                    klogprintf("syscall_kernel_rsp0 not set or out of range\n");
                }
            }
            /* User faults must not freeze the whole CPU — that masked the
             * post-getpid hang as a silent lockup with a blinking cursor. */
            {
                extern thread_t *thread_current(void);
                extern thread_t *thread_get_current_user(void);
                extern uint64_t g_last_syscall_nr;
                thread_t *ft = thread_current();
                if (!ft || ft->ring != 3)
                    ft = thread_get_current_user();
                if (ft) {
                    uintptr_t start = 0, end = 0;
                    uint64_t offset = 0;
                    int kind = 0, prot = 0;
                    struct fs_file *file = NULL;
                    if (user_vma_lookup_after(ft, (uintptr_t)cr2, &start, &end,
                                              &kind, &prot, &file, &offset) == 0 &&
                        cr2 >= start && cr2 < end) {
                        klogprintf("fault-vma: [0x%llx,0x%llx) prot=%d kind=%d off=0x%llx file=%s\n",
                            (unsigned long long)start, (unsigned long long)end,
                            prot, kind, (unsigned long long)offset,
                            file && file->path ? file->path : "(anonymous)");
                    } else {
                        klogprintf("fault-vma: no mapping for 0x%llx\n",
                            (unsigned long long)cr2);
                    }
                    if (file)
                        fs_file_free(file);

                    /* Temporary diagnosis for xfce4-session's call through
                     * xfce_screensaver_new@plt (Debian trixie PIE at 0x400000).
                     * Read the GOT via this task's leaf, never kernel VA. */
                    if (regs->rip == 0xf816) {
                        syscall_xfce_map_dump(ft);
                        const uint64_t got_va = 0x441ff8ULL;
                        uint64_t got_pa = 0;
                        klogprintf("xfce-plt-diag: name=%s mm=%p cr3=0x%llx\n",
                            ft->name[0] ? ft->name : "?", (void *)ft->mm,
                            (unsigned long long)paging_read_cr3());
                        if (ft->mm && mm_va_leaf_pa(ft->mm, got_va, &got_pa) == 0 &&
                            got_pa + (got_va & 0xfffULL) + sizeof(uint64_t) <=
                                (uint64_t)MMIO_IDENTITY_LIMIT) {
                            uint64_t got = *(const volatile uint64_t *)(uintptr_t)
                                (got_pa + (got_va & 0xfffULL));
                            klogprintf("xfce-plt: got_va=0x%llx value=0x%llx page_pa=0x%llx\n",
                                (unsigned long long)got_va,
                                (unsigned long long)got,
                                (unsigned long long)got_pa);
                            uint64_t target_pa = 0;
                            if (got >= 0x10000 && (got & 0xfffULL) <= 0xff8 &&
                                mm_va_leaf_pa(ft->mm, got, &target_pa) == 0 &&
                                target_pa + (got & 0xfffULL) + 8 <= (uint64_t)MMIO_IDENTITY_LIMIT) {
                                const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)
                                    (target_pa + (got & 0xfffULL));
                                klogprintf("xfce-plt-target: va=0x%llx pa=0x%llx bytes=%02x%02x%02x%02x%02x%02x%02x%02x\n",
                                    (unsigned long long)got,
                                    (unsigned long long)(target_pa + (got & 0xfffULL)),
                                    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
                                if (p[0] == 0xff && p[1] == 0x25) {
                                    int32_t disp = (int32_t)((uint32_t)p[2] |
                                        ((uint32_t)p[3] << 8) | ((uint32_t)p[4] << 16) |
                                        ((uint32_t)p[5] << 24));
                                    uint64_t slot = got + 6 + (int64_t)disp;
                                    uint64_t slot_pa = 0;
                                    if ((slot & 0xfffULL) <= 0xff8 &&
                                        mm_va_leaf_pa(ft->mm, slot, &slot_pa) == 0 &&
                                        slot_pa + (slot & 0xfffULL) + 8 <= (uint64_t)MMIO_IDENTITY_LIMIT) {
                                        uint64_t dest = *(const volatile uint64_t *)(uintptr_t)
                                            (slot_pa + (slot & 0xfffULL));
                                        klogprintf("xfce-plt-chain: slot=0x%llx value=0x%llx\n",
                                            (unsigned long long)slot, (unsigned long long)dest);
                                    }
                                }
                            } else {
                                klogprintf("xfce-plt-target: va=0x%llx not mapped\n",
                                    (unsigned long long)got);
                            }
                            {
                                uintptr_t gs = 0, ge = 0;
                                uint64_t goff = 0;
                                int gkind = 0, gprot = 0;
                                struct fs_file *gf = NULL;
                                int grc = user_vma_lookup_after(ft, (uintptr_t)got,
                                    &gs, &ge, &gkind, &gprot, &gf, &goff);
                                user_vma_debug_xfce_overlaps(ft, (uintptr_t)got);
                                if (grc == 0 && got >= gs && got < ge)
                                    klogprintf("xfce-target-vma: start=0x%llx end=0x%llx file=%s off=0x%llx prot=%d kind=%d f=%p refs=%d\n",
                                        (unsigned long long)gs, (unsigned long long)ge,
                                        gf && gf->path ? gf->path : "(anonymous)",
                                        (unsigned long long)(goff + got - gs), gprot, gkind,
                                        (void *)gf, gf ? gf->refcount : 0);
                                else
                                    klogprintf("xfce-target-vma: no mapping for 0x%llx\n",
                                        (unsigned long long)got);
                                if (gf) fs_file_free(gf);
                            }
                        } else {
                            klogprintf("xfce-plt: got_va=0x%llx not mapped\n",
                                (unsigned long long)got_va);
                        }
                    }

                    /* A null-data fault can follow execution of a zero-filled
                     * executable mapping. Report the VMA at RIP as well as
                     * the faulting data address above, including the backing
                     * file and its expected offset. */
                    {
                        uintptr_t rip_start = 0, rip_end = 0;
                        uint64_t rip_offset = 0;
                        int rip_kind = 0, rip_prot = 0;
                        struct fs_file *rip_file = NULL;
                        int rip_rc = user_vma_lookup_after(ft, (uintptr_t)regs->rip,
                            &rip_start, &rip_end, &rip_kind, &rip_prot,
                            &rip_file, &rip_offset);
                        if (rip_rc == 0 && regs->rip >= rip_start &&
                            regs->rip < rip_end) {
                            uint64_t rip_pa = 0;
                            int have_pa = ft->mm &&
                                mm_va_leaf_pa(ft->mm, regs->rip, &rip_pa) == 0;
                            klogprintf("fault-rip-vma: [0x%llx,0x%llx) prot=%d kind=%d "
                                       "file=%s off=0x%llx size=0x%llx page_pa=0x%llx mm_cr3=0x%llx live_cr3=0x%llx\n",
                                (unsigned long long)rip_start,
                                (unsigned long long)rip_end,
                                rip_prot, rip_kind,
                                (rip_file && rip_file->path) ? rip_file->path : "(anonymous)",
                                (unsigned long long)(rip_offset + (regs->rip - rip_start)),
                                (unsigned long long)(rip_file ? rip_file->size : 0),
                                (unsigned long long)(have_pa ? rip_pa : 0),
                                (unsigned long long)(ft->mm ? ft->mm->cr3 : 0),
                                (unsigned long long)paging_read_cr3());
                        } else {
                            klogprintf("fault-rip-vma: no mapping for 0x%llx\n",
                                (unsigned long long)regs->rip);
                        }
                        if (rip_file)
                            fs_file_free(rip_file);
                    }
                }
                uint64_t frame14 = ft && ft->syscall_frame_kbuf
                    ? ft->syscall_frame_kbuf[14] : 0;
                uint64_t frame13 = ft && ft->syscall_frame_kbuf
                    ? ft->syscall_frame_kbuf[13] : 0;
                klogprintf("user-pf-fatal: tid=%llu name=%s parent=%d frame14=0x%llx global_sc=%llu rip=0x%llx rax=0x%llx cr2=0x%llx err=0x%llx fs=0x%llx rsp=0x%llx saved_rip=0x%llx saved_rsp=0x%llx frame13=0x%llx fork_trap=0x%llx fork_rip=0x%llx\n",
                        (unsigned long long)(ft && ft->tid ? ft->tid : 0),
                        (ft && ft->name[0]) ? ft->name : "?",
                        ft ? ft->parent_tid : -1,
                        (unsigned long long)frame14,
                        (unsigned long long)g_last_syscall_nr,
                        (unsigned long long)regs->rip,
                        (unsigned long long)regs->rax,
                        (unsigned long long)cr2,
                        (unsigned long long)regs->error_code,
                        (unsigned long long)(ft ? ft->user_fs_base : 0),
                        (unsigned long long)regs->rsp,
                        (unsigned long long)(ft ? ft->saved_user_rip : 0),
                        (unsigned long long)(ft ? ft->saved_user_rsp : 0),
                        (unsigned long long)frame13,
                        (unsigned long long)(ft ? ft->fork_child_trap_rip : 0),
                        (unsigned long long)(ft ? ft->fork_child_user_rip : 0));
            }
            if (regs->rip == 0 && regs->rsp >= 0x200000ULL &&
                regs->rsp + 16ULL < (uint64_t)MMIO_IDENTITY_LIMIT) {
                uint64_t s0 = 0, s1 = 0;
                thread_t *ft2 = thread_current();
                if (!ft2 || ft2->ring != 3)
                    ft2 = thread_get_current_user();
                mm_t *fmm = (ft2 && ft2->mm && ft2->mm != mm_kernel()) ? ft2->mm : NULL;
                if (fmm) {
                    uint64_t leaf = 0;
                    if (mm_va_leaf_pa(fmm, regs->rsp, &leaf) == 0) {
                        uint64_t page = leaf & ~0xFFFULL;
                        if (page != (regs->rsp & ~0xFFFULL)) {
                            s0 = *(uint64_t *)(uintptr_t)(page + (regs->rsp & 0xFFFULL));
                            s1 = *(uint64_t *)(uintptr_t)(page + ((regs->rsp + 8) & 0xFFFULL));
                        }
                    }
                } else {
                    uint64_t *sp = (uint64_t *)(uintptr_t)regs->rsp;
                    s0 = sp[0];
                    s1 = sp[1];
                }
                klogprintf_logonly("user-pf-null-rip: rsp=0x%llx [0]=0x%llx [1]=0x%llx rbp=0x%llx rdi=0x%llx\n",
                        (unsigned long long)regs->rsp,
                        (unsigned long long)s0,
                        (unsigned long long)s1,
                        (unsigned long long)regs->rbp,
                        (unsigned long long)regs->rdi);
            }
            syscall_user_fatal_exit(11);
            return;
        }
        for (;;) { asm volatile("sti; hlt" ::: "memory"); }
}

static void gp_fault_handler(cpu_registers_t* regs){
    boot_brk_fault((regs->cs & 3) == 3 ? 0xE4 : 0xE3);
    if ((regs->cs & 3) != 3) {
        vga_raw_hex("KGP rip=", regs->rip);
        vga_raw_hex("KGP err=", regs->error_code);
    }
    if ((regs->cs & 3) == 3) {
        /* #GP previously killed user tasks without recording fault context. */
        static unsigned user_gp_trace_left = 16;
        if (user_gp_trace_left) {
            user_gp_trace_left--;
            thread_t *gt = thread_current();
            if (!gt || gt->ring != 3)
                gt = thread_get_current_user();
            extern uint64_t g_last_syscall_nr;
            uint64_t task_sc = gt && gt->syscall_frame_kbuf
                ? gt->syscall_frame_kbuf[14] : g_last_syscall_nr;
            klogprintf_logonly(
                "user-gp-fatal: tid=%llu name=%s sc=%llu rip=0x%llx err=0x%llx "
                "cs=0x%llx ss=0x%llx rsp=0x%llx rax=0x%llx rbx=0x%llx "
                "rcx=0x%llx rdx=0x%llx rsi=0x%llx rdi=0x%llx\n",
                (unsigned long long)(gt && gt->tid ? gt->tid : 0),
                gt && gt->name[0] ? gt->name : "?",
                (unsigned long long)task_sc,
                (unsigned long long)regs->rip,
                (unsigned long long)regs->error_code,
                (unsigned long long)regs->cs,
                (unsigned long long)regs->ss,
                (unsigned long long)regs->rsp,
                (unsigned long long)regs->rax,
                (unsigned long long)regs->rbx,
                (unsigned long long)regs->rcx,
                (unsigned long long)regs->rdx,
                (unsigned long long)regs->rsi,
                (unsigned long long)regs->rdi);
            uint64_t code_pa = 0;
            if (gt && gt->mm &&
                mm_va_leaf_pa(gt->mm, regs->rip, &code_pa) == 0) {
                uint64_t code_addr = code_pa + (regs->rip & 0xFFFULL);
                if (code_addr + 8u <= (uint64_t)MMIO_IDENTITY_LIMIT &&
                    (regs->rip & 0xFFFULL) <= 0xFF8u) {
                    const volatile uint8_t *code =
                        (const volatile uint8_t *)(uintptr_t)code_addr;
                    klogprintf_logonly("user-gp-code: va=0x%llx bytes=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                        (unsigned long long)regs->rip, code[0], code[1],
                        code[2], code[3], code[4], code[5], code[6], code[7]);
                }
            }
        }
        // ash GPF @ 0x801738 ("ls"): dump leaf state for the watch VA.
        if (regs->rip >= MM_ASH_WATCH_LO && regs->rip < MM_ASH_WATCH_HI) {
            thread_t *gt = thread_current();
            if (!gt || gt->ring != 3)
                gt = thread_get_current_user();
            mm_dbg_ash_watch_thread("GPF-ash-rip", gt);
        }
        syscall_user_fatal_exit(11); /* SIGSEGV */
    }
    
    (void)regs;
    for(;;){ asm volatile("sti; hlt" ::: "memory"); }
}

static void apic_ipi_resched_handler(cpu_registers_t *regs) {
        (void)regs;
        /* Wake target CPU from hlt; scheduler runs in thread context, not here. */
        apic_eoi();
}

static void df_fault_handler(cpu_registers_t* regs){
        // Double Fault (#DF) — используем отдельный IST стек, чтобы избежать triple fault
        boot_brk_fault(0xE5);
        vga_raw_line("DOUBLE FAULT");
        vga_raw_hex("KDF rip=", regs->rip);
        klogprintf("DOUBLE FAULT\n");
        dump("double fault", "kernel", regs, 0, regs->error_code, false);
        // Застываем в безопасной петле с включёнными прерываниями
        for(;;){ asm volatile("sti; hlt" ::: "memory"); }
}

void isr_dispatch(cpu_registers_t* regs) {
        uint8_t vec = (uint8_t)regs->interrupt_number;

        // Если пришёл IRQ1 (клавиатура) — гарантируем EOI даже при отсутствии обработчика
        if (vec == 33) {
                if (isr_handlers[vec]) {
                        isr_handlers[vec](regs);
                }
                pic_send_eoi(1);
        } else if (vec >= 32 && vec <= 47) {
                // IRQ 32..47: EOI required
                if (isr_handlers[vec]) {
                        isr_handlers[vec](regs);
                } else {
                        qemu_debug_printf("Unhandled IRQ %d\n", vec - 32);
                }
                pic_send_eoi(vec - 32);
        } else if (isr_handlers[vec]) {
                // Any other vector: call registered handler if present (e.g., int 0x80, APIC)
                isr_handlers[vec](regs);
        } else if (vec < 32) {
                // Exceptions 0..31 without specific handler: print and halt
                vga_raw_hex("EXC vec=", vec);
                vga_raw_hex("EXC rip=", regs->rip);
                for (;;);
        } else {
                // Unknown vector
                qemu_debug_printf("Unknown interrupt %d (0x%x)\n", vec, vec);
                qemu_debug_printf("RIP: 0x%x, RSP: 0x%x\n", regs->rip, regs->rsp);
                for (;;);
        }

        /* Deliver pending signals on return to ring3 from IRQ/IPI/int0x80.
         * Skip CPU exceptions (0..31): #PF fatal paths can still fall through
         * with a dead user frame (rip=0) and must not try to build a sigframe. */
        if (regs && (regs->cs & 3) == 3 && vec >= 32)
                (void)maybe_deliver_pending_signal_iretq(regs);
}

void idt_set_gate(uint8_t num, uint64_t handler, uint16_t selector, uint8_t flags) {
        idt[num].offset_low = handler & 0xFFFF;
        idt[num].offset_mid = (handler >> 16) & 0xFFFF;
        idt[num].offset_high = (handler >> 32) & 0xFFFFFFFF;
        idt[num].selector = selector;
        idt[num].ist = 0;
        idt[num].flags = flags;
        idt[num].reserved = 0;
}

void idt_set_handler(uint8_t num, void (*handler)(cpu_registers_t*)) {
        isr_handlers[num] = handler;
}

void idt_load_cpu(void) {
        asm volatile("lidt %0" : : "m"(idt_ptr) : "memory");
}

void idt_init() {
        idt_ptr.limit = sizeof(idt) - 1;
        idt_ptr.base = (uint64_t)&idt;
        
        for (int i = 0; i < 256; i++) {
                idt_set_gate(i, isr_stub_table[i], 0x08, 0x8E);
        }
        
        // Register detailed page fault handler
        idt_set_handler(14, page_fault_handler);
        // Register divide-by-zero handler (#0)
        idt_set_handler(0, div_zero_handler);
        idt_set_handler(1, debug_fault_handler);
        // Register UD handler (#6)
        idt_set_handler(6, ud_fault_handler);
        // Register GP fault handler (#13)
        idt_set_handler(13, gp_fault_handler);
        // Register DF handler (#8) and put it on IST1
        idt_set_handler(8, df_fault_handler);
        // Пометим IST=1 у вектора 8
        idt[8].ist = 1;
        
        // Register RTC handler (IRQ 8 = vector 40)
        idt_set_handler(40, rtc_handler);

        idt_set_handler(APIC_TIMER_VECTOR, apic_timer_handler);
        idt_set_handler(APIC_IPI_RESCHED_VECTOR, apic_ipi_resched_handler);

        idt_load_cpu();
}
