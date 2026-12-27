        #pragma once

        #include <stdint.h>

        #define OS_NAME "AxonOS"
        #define OS_VERSION "4.1.0" 
        #define OS_PREFIX "stable"
        #define OS_AUTHORS "Axon Team"

#if defined(AXON_EXPERIMENTAL_SMP) && AXON_EXPERIMENTAL_SMP
#define OS_BUILD_VERSION "#1 Multitasking " OS_NAME " " OS_PREFIX
#else
#define OS_BUILD_VERSION "#1 " OS_NAME " " OS_PREFIX
#endif

        /* Syscall globals (defined in syscall64/syscall.c). */
extern uint64_t syscall_user_return_rip;
extern uint64_t syscall_user_return_rax;
/* Per-CPU int0x80 snapshot slots (SMP_MAX_CPUS entries each). */
extern uint64_t syscall_user_return_rip_pc[];
extern uint64_t syscall_user_rsp_saved_pc[];
void syscall_set_user_brk(uintptr_t base);

int fault_try_grow_user_heap(uint64_t cr2);
int fault_try_mmap_lazy_anon(uint64_t cr2);
int fault_try_user_vma_nonpresent(uint64_t cr2, uint64_t err);
int syscall_try_handle_uaccess_fault(uint64_t fault_addr, uint64_t *resume_rip_out);

void kernel_sysfs_populate_default(void);
void syscall_net_ensure_resolv(void);
