/* Host-only executable allocator for an isolated module init-failure test. */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct allocation { size_t length; };
static long allocations;

void *
kmalloc (size_t size)
{
  size_t total = sizeof (struct allocation) + size;
  struct allocation *p = mmap (NULL, total, PROT_READ | PROT_WRITE | PROT_EXEC,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED)
    return NULL;
  p->length = total;
  allocations++;
  return p + 1;
}

void *
kcalloc (size_t n, size_t size)
{
  if (n && size > (size_t) -1 / n)
    return NULL;
  size_t length = n * size;
  void *p = kmalloc (length);
  if (p)
    memset (p, 0, length);
  return p;
}

void
kfree (void *p)
{
  if (p)
    {
      struct allocation *a = (struct allocation *) p - 1;
      size_t length = a->length;
      allocations--;
      munmap (a, length);
    }
}

void *
krealloc (void *p, size_t size)
{
  if (!p)
    return kmalloc (size);
  struct allocation *a = (struct allocation *) p - 1;
  size_t old = a->length - sizeof (*a);
  void *next = kmalloc (size);
  if (!next)
    return NULL;
  memcpy (next, p, old < size ? old : size);
  kfree (p);
  return next;
}

long kmod_test_allocations (void) { return allocations; }
void acquire (void *lock) { (void) lock; }
void release (void *lock) { (void) lock; }
void kprintf (const char *format, ...) { (void) format; }
void *fs_open (const char *path) { (void) path; return NULL; }
long fs_read (void *f, void *buf, size_t size, size_t offset)
{ (void) f; (void) buf; (void) size; (void) offset; return -1; }
void fs_file_free (void *f) { (void) f; }
