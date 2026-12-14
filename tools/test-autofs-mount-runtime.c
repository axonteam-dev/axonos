/* Host-only test: cc -std=c11 -Wall -Wextra -Werror -pthread
   -DAUTOFS_PROTOCOL=1 -Iinc tools/test-autofs-mount-runtime.c
   fs/virt/autofs_mount.c fs/virt/autofs.c fs/virt/autofs_proto.c -o TEST */
#include <autofs_mount.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

struct fixture
{
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  struct axon_autofs_mount mount;
  struct axon_autofs_slot slots[4];
  struct fs_file pipe;
  uint32_t token;
  int full;
  int canceled;
  int waiting;
  int sends;
  int result;
  int write_error;
  uint32_t sender_token;
};

static struct fixture *fixture;
void fs_file_get (struct fs_file *f) { ++f->refcount; }
void fs_file_free (struct fs_file *f) { --f->refcount; }

int
kernel_pipe_write_packet (struct fs_file *file, const void *data, size_t len)
{
  const axon_autofs_v5_packet_t *p = data;
  struct fixture *f = fixture;
  int rc;
  assert (file == &f->pipe && len == sizeof (*p));
  pthread_mutex_lock (&f->mutex);
  rc = f->write_error ? -5 : (f->full ? -11 : 0);
  if (!rc)
    {
      f->token = p->wait_queue_token;
      f->sends++;
      pthread_cond_broadcast (&f->cond);
    }
  pthread_mutex_unlock (&f->mutex);
  return rc;
}

static void lock (void *p) { pthread_mutex_lock (&((struct fixture *) p)->mutex); }
static void unlock (void *p) { pthread_mutex_unlock (&((struct fixture *) p)->mutex); }
static void wake (void *p, uint32_t token)
{
  struct fixture *f = p;
  assert (token);
  pthread_cond_broadcast (&f->cond);
}
static int wait_token (void *p, uint32_t token)
{
  struct fixture *f = p;
  assert (token);
  return -pthread_cond_wait (&f->cond, &f->mutex);
}
static int wait_pipe (void *p, struct fs_file *file)
{
  struct fixture *f = p;
  int rc;
  assert (file == &f->pipe);
  pthread_mutex_lock (&f->mutex);
  f->waiting = 1;
  pthread_cond_broadcast (&f->cond);
  while (f->full && !f->canceled)
    pthread_cond_wait (&f->cond, &f->mutex);
  rc = f->canceled ? -4 : 0;
  pthread_mutex_unlock (&f->mutex);
  return rc;
}
static void shutdown_wake (void *p)
{
  struct fixture *f = p;
  f->canceled = 1;
  pthread_cond_broadcast (&f->cond);
}
static void *lookup (void *p)
{
  struct fixture *f = p;
  f->result = axon_autofs_mount_lookup (&f->mount, 99, 1, 2, 3, 4, 5, 5);
  return 0;
}

static void *send_request (void *p)
{
  struct fixture *f = p;
  f->result = axon_autofs_request (&f->mount.core, 0, 1, 2, 3, 4, 5, 5,
                                    "first", 5, &f->sender_token);
  return 0;
}

int
main (void)
{
  struct fixture f = { .mutex = PTHREAD_MUTEX_INITIALIZER,
                       .cond = PTHREAD_COND_INITIALIZER,
                       .pipe = { .type = FS_TYPE_PIPE, .refcount = 1,
                                 .fs_private = PIPE_END_WRITE },
                       .full = 1 };
  struct axon_autofs_mount_options options = { .pipe_fd = 3, .pgrp = 42,
                                                .min_proto = 5, .max_proto = 5 };
  struct axon_autofs_mount_ops ops = { lock, unlock, wake, wait_token,
                                      wait_pipe, shutdown_wake };
  pthread_t thread;
  uint32_t second;
  int status;
  struct axon_autofs_dev_ioctl ctl;
  fixture = &f;
  assert (!axon_autofs_mount_init (&f.mount, f.slots, 4, &options, &f.pipe,
                                   &ops, &f));
  assert (f.pipe.refcount == 2);
  axon_init_autofs_dev_ioctl (&ctl);
  assert (axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_PROTOVER,
                                  &ctl, 99) == -13);
  assert (!axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_PROTOVER,
                                   &ctl, 42) && ctl.protover.version == 5);
  assert (!axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_PROTOSUBVER,
                                   &ctl, 42) && ctl.protosubver.sub_version == 5);
  ctl.timeout.timeout = 30;
  assert (!axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_TIMEOUT,
                                   &ctl, 42) && ctl.timeout.timeout == 0);
  ctl.timeout.timeout = 0;
  assert (!axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_TIMEOUT,
                                   &ctl, 42) && ctl.timeout.timeout == 30);
  assert (axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_EXPIRE,
                                  &ctl, 42) == -95);
  assert (axon_autofs_mount_lookup (&f.mount, 42, 1, 2, 3, 4, 5, 5) == 1);
  assert (!pthread_create (&thread, 0, lookup, &f));
  pthread_mutex_lock (&f.mutex);
  while (!f.waiting)
    pthread_cond_wait (&f.cond, &f.mutex);
  assert (!f.sends);
  f.full = 0;
  pthread_cond_broadcast (&f.cond);
  while (!f.sends)
    pthread_cond_wait (&f.cond, &f.mutex);
  pthread_mutex_unlock (&f.mutex);
  assert (axon_autofs_mount_reply (&f.mount, f.token, 0, 99, 0) == -1);
  ctl.ready.token = f.token;
  assert (axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_READY,
                                  &ctl, 99) == -13);
  assert (!axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_READY,
                                   &ctl, 42));
  assert (!pthread_join (thread, 0));
  assert (!f.result);
  pthread_mutex_lock (&f.mutex);
  f.sends = 0;
  pthread_mutex_unlock (&f.mutex);
  assert (!pthread_create (&thread, 0, lookup, &f));
  pthread_mutex_lock (&f.mutex);
  while (!f.sends)
    pthread_cond_wait (&f.cond, &f.mutex);
  pthread_mutex_unlock (&f.mutex);
  ctl.fail.token = f.token;
  ctl.fail.status = -19;
  assert (!axon_autofs_mount_ioctl (&f.mount, AXON_AUTOFS_DEV_IOCTL_FAIL,
                                   &ctl, 42));
  assert (!pthread_join (thread, 0));
  assert (f.result == -19);
  pthread_mutex_lock (&f.mutex);
  f.full = 1;
  f.waiting = 0;
  pthread_mutex_unlock (&f.mutex);
  assert (!pthread_create (&thread, 0, lookup, &f));
  pthread_mutex_lock (&f.mutex);
  while (!f.waiting)
    pthread_cond_wait (&f.cond, &f.mutex);
  pthread_mutex_unlock (&f.mutex);
  axon_autofs_mount_shutdown (&f.mount);
  assert (!pthread_join (thread, 0));
  assert (f.result == -2);
  assert (!axon_autofs_mount_destroy (&f.mount));
  assert (f.pipe.refcount == 1);
  /* Independent core requests: one sender sleeps on a full pipe while the
     next encounters a fatal write error. The first must be canceled too. */
  f.full = 1;
  f.waiting = f.canceled = f.write_error = 0;
  assert (!axon_autofs_mount_init (&f.mount, f.slots, 4, &options, &f.pipe,
                                    &ops, &f));
  assert (!pthread_create (&thread, 0, send_request, &f));
  pthread_mutex_lock (&f.mutex);
  while (!f.waiting)
    pthread_cond_wait (&f.cond, &f.mutex);
  f.write_error = 1;
  pthread_mutex_unlock (&f.mutex);
  assert (!axon_autofs_request (&f.mount.core, 0, 1, 2, 3, 4, 5, 5,
                                "second", 6, &second));
  pthread_mutex_lock (&f.mutex);
  assert (f.canceled);
  pthread_mutex_unlock (&f.mutex);
  assert (!pthread_join (thread, 0));
  assert (!f.result);
  assert (!axon_autofs_result (&f.mount.core, f.sender_token, &status)
          && status == -2);
  assert (!axon_autofs_result (&f.mount.core, second, &status) && status == -2);
  assert (!axon_autofs_put (&f.mount.core, f.sender_token));
  assert (!axon_autofs_put (&f.mount.core, second));
  axon_autofs_mount_shutdown (&f.mount);
  assert (!axon_autofs_mount_destroy (&f.mount));
  assert (f.pipe.refcount == 1);
  puts ("PASS: autofs runtime full pipe, reply and shutdown");
  return 0;
}
