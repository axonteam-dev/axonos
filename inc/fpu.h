#pragma once
#include <stddef.h>

struct thread;

/* Per-CPU FPU/SSE/AVX bring-up (CR0/CR4/XCR0). Safe to call more than once. */
void fpu_init_cpu(void);
int fpu_thread_init(struct thread *thread);
void fpu_thread_destroy(struct thread *thread);
void fpu_thread_fork(struct thread *parent, struct thread *child);
void fpu_switch(struct thread *prev, struct thread *next);
/* Linux-compatible signal image: caller supplies a 64-byte aligned buffer. */
size_t fpu_signal_image_size(void);
int fpu_signal_save(void *image, size_t size);
int fpu_signal_restore(const void *image, size_t size);
void fpu_signal_reset(void);
