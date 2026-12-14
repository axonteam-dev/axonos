#define _POSIX_C_SOURCE 200809L
/* Host exercise of the kernel scheduler adapter; not a guest SMP test. */
#include <autofs_wait.h>
#include <thread.h>
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

static pthread_mutex_t runtime_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sched = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static _Thread_local thread_t current;
static int blocked;

void acquire_irqsave(spinlock_t *l, unsigned long *flags)
{ (void)l; *flags = 0; assert(!pthread_mutex_lock(&runtime_lock)); }
void release_irqrestore(spinlock_t *l, unsigned long flags)
{ (void)l; (void)flags; assert(!pthread_mutex_unlock(&runtime_lock)); }
thread_t *thread_current(void) { return &current; }
int thread_block_current_atomic(void)
{
  pthread_mutex_lock(&sched);
  blocked = 1;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&sched);
  return 1;
}
void thread_block_with_timeout(int pid, uint32_t timeout)
{ (void)pid; (void)timeout; (void)thread_block_current_atomic(); }
void thread_unblock(int tid)
{
  assert(tid == 1);
  pthread_mutex_lock(&sched);
  blocked = 0;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&sched);
}
void thread_yield(void)
{
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec++;
  pthread_mutex_lock(&sched);
  while (blocked)
    if (pthread_cond_timedwait(&cv, &sched, &until) == ETIMEDOUT) {
      blocked = 0;
      break;
    }
  pthread_mutex_unlock(&sched);
}

struct fixture {
  struct axon_autofs_wait wait;
  const struct axon_autofs_mount_ops *ops;
  int result;
};
static void *token_waiter(void *arg)
{
  struct fixture *f = arg;
  current.tid = 1;
  f->ops->lock(&f->wait);
  f->result = f->ops->wait_token(&f->wait, 123);
  f->ops->unlock(&f->wait);
  return NULL;
}
static void *pipe_waiter(void *arg)
{
  struct fixture *f = arg;
  current.tid = 1;
  f->result = f->ops->wait_pipe(&f->wait, NULL);
  return NULL;
}
static void wait_blocked(void)
{
  pthread_mutex_lock(&sched);
  while (!blocked) pthread_cond_wait(&cv, &sched);
  pthread_mutex_unlock(&sched);
}
int main(void)
{
  struct fixture f = {0};
  pthread_t thread;
  axon_autofs_wait_init(&f.wait);
  f.ops = axon_autofs_wait_ops();
  assert(!pthread_create(&thread, NULL, token_waiter, &f));
  wait_blocked();
  f.ops->lock(&f.wait);
  f.ops->wake(&f.wait, 123);
  f.ops->unlock(&f.wait);
  assert(!pthread_join(thread, NULL) && f.result == 0);
  assert(!pthread_create(&thread, NULL, pipe_waiter, &f));
  wait_blocked();
  f.ops->lock(&f.wait);
  f.ops->shutdown_wake(&f.wait);
  f.ops->unlock(&f.wait);
  assert(!pthread_join(thread, NULL) && f.result == -2);
  current.tid = 1;
  assert(f.ops->wait_pipe(&f.wait, NULL) == -2);
  puts("PASS: autofs scheduler token wake and persistent pipe cancellation");
}
