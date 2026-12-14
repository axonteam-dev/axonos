/* Scheduler bridge for the autofs request runtime. */
#include <autofs_wait.h>
#include <thread.h>
#include <string.h>

#if (defined(AUTOFS_FS) && AUTOFS_FS) || (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL)
#define A_EINTR 4
#define A_EAGAIN 11
#define A_ENOENT 2

static void wait_lock(void *arg)
{
  struct axon_autofs_wait *w = arg;
  unsigned long flags;
  acquire_irqsave(&w->lock, &flags);
  w->irqflags = flags;
}

static void wait_unlock(void *arg)
{
  struct axon_autofs_wait *w = arg;
  release_irqrestore(&w->lock, w->irqflags);
}

static int wait_add(struct axon_autofs_wait *w, int tid, uint32_t token)
{
  for (int i = 0; i < AXON_AUTOFS_WAITERS; i++)
    if (!w->waiters[i].tid) {
      w->waiters[i].tid = tid;
      w->waiters[i].token = token;
      return i;
    }
  return -1;
}

static void wait_wake(void *arg, uint32_t token)
{
  struct axon_autofs_wait *w = arg;
  for (int i = 0; i < AXON_AUTOFS_WAITERS; i++)
    if (w->waiters[i].tid && w->waiters[i].token == token)
      thread_unblock(w->waiters[i].tid);
}

static int interrupted(thread_t *t)
{
  return t && (t->pending_signals & ~t->saved_sig_mask);
}

/* Called with w->lock held, returns with it held. */
static int wait_token(void *arg, uint32_t token)
{
  struct axon_autofs_wait *w = arg;
  thread_t *t = thread_current();
  if (!t || !t->tid || interrupted(t))
    return -A_EINTR;
  int slot = wait_add(w, (int)t->tid, token);
  if (slot < 0)
    return -A_EAGAIN;
  if (!thread_block_current_atomic()) {
    w->waiters[slot].tid = 0;
    return -A_EINTR;
  }
  /* A signal can arrive after the first check but before blocking. */
  if (interrupted(t))
    thread_unblock((int)t->tid);
  wait_unlock(w);
  thread_yield();
  wait_lock(w);
  w->waiters[slot].tid = 0;
  return interrupted(t) ? -A_EINTR : 0;
}

/* Pipe writes are retried after a bounded sleep. Register before blocking
 * under the cancellation lock so shutdown cannot lose its wakeup. */
static int wait_pipe(void *arg, struct fs_file *pipe)
{
  struct axon_autofs_wait *w = arg;
  thread_t *t = thread_current();
  (void)pipe;
  if (!t || !t->tid || interrupted(t))
    return -A_EINTR;
  wait_lock(w);
  if (w->canceled) {
    wait_unlock(w);
    return -A_ENOENT;
  }
  int slot = wait_add(w, (int)t->tid, 0);
  if (slot < 0) {
    wait_unlock(w);
    return -A_EAGAIN;
  }
  thread_block_with_timeout((int)t->tid, 10);
  if (interrupted(t))
    thread_unblock((int)t->tid);
  wait_unlock(w);
  thread_yield();
  wait_lock(w);
  w->waiters[slot].tid = 0;
  int rc = w->canceled ? -A_ENOENT : interrupted(t) ? -A_EINTR : 0;
  wait_unlock(w);
  return rc;
}

static void wait_shutdown(void *arg)
{
  struct axon_autofs_wait *w = arg;
  w->canceled = 1;
  for (int i = 0; i < AXON_AUTOFS_WAITERS; i++)
    if (w->waiters[i].tid)
      thread_unblock(w->waiters[i].tid);
}

void axon_autofs_wait_init(struct axon_autofs_wait *w)
{
  if (w) memset(w, 0, sizeof(*w));
}

const struct axon_autofs_mount_ops *axon_autofs_wait_ops(void)
{
  static const struct axon_autofs_mount_ops ops = {
    wait_lock, wait_unlock, wait_wake, wait_token, wait_pipe, wait_shutdown
  };
  return &ops;
}
#endif
