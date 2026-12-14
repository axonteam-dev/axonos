/* Host-only shims for negative loader tests. Never linked into AxonOS. */
#include <stdlib.h>
#include <stdarg.h>
#include <stddef.h>

static long allocations;

void *kmalloc(size_t size) {
    void *p = malloc(size);
    if (p) allocations++;
    return p;
}
void *kcalloc(size_t n, size_t size) {
    void *p = calloc(n, size);
    if (p) allocations++;
    return p;
}
void *krealloc(void *p, size_t size) {
    void *result = realloc(p, size);
    if (result && !p) allocations++;
    return result;
}
void kfree(void *p) {
    if (p) allocations--;
    free(p);
}
long kmod_test_allocations(void) { return allocations; }
void acquire(void *lock) { (void)lock; }
void release(void *lock) { (void)lock; }
void kprintf(const char *format, ...) { (void)format; }
void *fs_open(const char *path) { (void)path; return NULL; }
long fs_read(void *file, void *buffer, size_t size, size_t offset) {
    (void)file; (void)buffer; (void)size; (void)offset;
    return -1;
}
void fs_file_free(void *file) { (void)file; }
