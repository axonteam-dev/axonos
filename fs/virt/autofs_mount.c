/* Direct-v5 runtime adapter. VFS registration and scheduler integration are
   deliberately separate: neither may manufacture a successful lookup. */
#include <autofs_mount.h>
#include <kernel_pipe.h>
#include <string.h>

#if (defined(AUTOFS_FS) && AUTOFS_FS) || (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL)
#define A_ENOENT 2
#define A_EINTR 4
#define A_EAGAIN 11
#define A_EBUSY 16
#define A_EINVAL 22
#define A_EOVERFLOW 75
#define A_EOPNOTSUPP 95
#define A_EPERM 1
#define A_EACCES 13

static void
mount_lock (void *arg)
{
  struct axon_autofs_mount *m = arg;
  m->ops.lock (m->context);
}

static void
mount_unlock (void *arg)
{
  struct axon_autofs_mount *m = arg;
  m->ops.unlock (m->context);
}

static void
mount_wake (void *arg, uint32_t token)
{
  struct axon_autofs_mount *m = arg;
  m->ops.wake (m->context, token);
}

static int
mount_send (void *arg, const axon_autofs_v5_packet_t *packet)
{
  struct axon_autofs_mount *m = arg;
  int rc, stopping;
  for (;;)
    {
      mount_lock (m);
      stopping = m->shutting_down || m->core.catatonic;
      mount_unlock (m);
      if (stopping)
        return -A_ENOENT;
      rc = kernel_pipe_write_packet (m->pipe, packet, sizeof (*packet));
      if (!rc)
        return 0;
      if (rc != -A_EAGAIN)
        break;
      rc = m->ops.wait_pipe (m->context, m->pipe);
      if (rc)
        {
          if (rc > 0)
            rc = -A_EINTR;
          break;
        }
    }
  /* A failed send makes the whole core catatonic. Other senders may already
     be asleep waiting for pipe space, so wake them as well as token waiters.
     Set catatonic first: a racing sender must not miss cancellation and go
     back to sleep. shutdown_wake provides persistent cancellation. */
  axon_autofs_catatonic (&m->core);
  mount_lock (m);
  m->ops.shutdown_wake (m->context);
  mount_unlock (m);
  return rc;
}

static int
enter (struct axon_autofs_mount *m)
{
  int rc = 0;
  mount_lock (m);
  if (m->shutting_down)
    rc = -A_ENOENT;
  else if (m->active == (unsigned int) -1)
    rc = -A_EOVERFLOW;
  else
    m->active++;
  mount_unlock (m);
  return rc;
}

static void
leave (struct axon_autofs_mount *m)
{
  mount_lock (m);
  m->active--;
  mount_unlock (m);
}

int
axon_autofs_mount_init (struct axon_autofs_mount *m,
                        struct axon_autofs_slot *slots, size_t capacity,
                        const struct axon_autofs_mount_options *options,
                        struct fs_file *pipe,
                        const struct axon_autofs_mount_ops *ops, void *context)
{
  const struct axon_autofs_ops core_ops = {
    mount_lock, mount_unlock, mount_wake, mount_send
  };
  int rc;
  if (!m || !options || !pipe || !ops || !ops->lock || !ops->unlock
      || !ops->wake || !ops->wait_token || !ops->wait_pipe
      || !ops->shutdown_wake || pipe->type != FS_TYPE_PIPE
      || !fs_pipe_is_write_end (pipe) || options->pipe_fd < 0
      || !options->pgrp || options->pgrp > 0x7fffffffU
      || options->uid == UINT32_MAX || options->gid == UINT32_MAX
      || options->min_proto > options->max_proto)
    return -A_EINVAL;
  if (options->min_proto > 5 || options->max_proto < 5)
    return -A_EOPNOTSUPP;
  memset (m, 0, sizeof (*m));
  m->options = *options;
  m->ops = *ops;
  m->context = context;
  m->pipe = pipe;
  rc = axon_autofs_init (&m->core, slots, capacity, AXON_AUTOFS_DIRECT,
                         &core_ops, m);
  if (rc)
    return rc;
  fs_file_get (pipe);
  return 0;
}

int
axon_autofs_mount_lookup (struct axon_autofs_mount *m, uint32_t pgrp,
                          uint32_t dev, uint64_t ino, uint32_t uid,
                          uint32_t gid, uint32_t pid, uint32_t tgid)
{
  uint32_t token;
  int rc, status;
  if (!m)
    return -A_EINVAL;
  rc = enter (m);
  if (rc)
    return rc;
  if (pgrp && pgrp == m->options.pgrp)
    {
      leave (m);
      return 1;
    }
  /* Linux direct-root requests use the dummy name. */
  rc = axon_autofs_request (&m->core, 0, dev, ino, uid, gid, pid, tgid,
                            " ", 1, &token);
  if (!rc)
    {
      mount_lock (m);
      while ((rc = axon_autofs_result_locked (&m->core, token, &status))
             == -A_EAGAIN)
        {
          rc = m->ops.wait_token (m->context, token);
          if (rc)
            {
              if (rc > 0)
                rc = -A_EINTR;
              break;
            }
        }
      mount_unlock (m);
      if (!rc)
        rc = status;
      axon_autofs_put (&m->core, token);
    }
  leave (m);
  return rc;
}

int
axon_autofs_mount_reply (struct axon_autofs_mount *m, uint32_t token,
                         int status, uint32_t pgrp, int privileged)
{
  int rc;
  if (!m)
    return -A_EINVAL;
  rc = enter (m);
  if (rc)
    return rc;
  if (!privileged && (!pgrp || pgrp != m->options.pgrp))
    rc = -A_EPERM;
  else
    rc = axon_autofs_reply (&m->core, token, status);
  leave (m);
  return rc;
}

int
axon_autofs_mount_catatonic (struct axon_autofs_mount *m, uint32_t pgrp,
                             int privileged)
{
  int rc;
  if (!m)
    return -A_EINVAL;
  rc = enter (m);
  if (rc)
    return rc;
  if (!privileged && (!pgrp || pgrp != m->options.pgrp))
    rc = -A_EPERM;
  else
    {
      axon_autofs_catatonic (&m->core);
      mount_lock (m);
      m->ops.shutdown_wake (m->context);
      mount_unlock (m);
    }
  leave (m);
  return rc;
}

int
axon_autofs_mount_ioctl (struct axon_autofs_mount *m, unsigned int command,
                         struct axon_autofs_dev_ioctl *param, uint32_t pgrp)
{
  int rc;
  if (!m || !param)
    return -A_EINVAL;
  /* Linux requires the owning process group even for CAP_SYS_ADMIN, except
     that an administrator may make a mount catatonic for recovery. */
  if (command != AXON_AUTOFS_DEV_IOCTL_CATATONIC
      && (!pgrp || pgrp != m->options.pgrp))
    return -A_EACCES;

  switch (command)
    {
    case AXON_AUTOFS_DEV_IOCTL_READY:
      return axon_autofs_mount_reply (m, param->ready.token, 0, pgrp, 0);
    case AXON_AUTOFS_DEV_IOCTL_FAIL:
      return axon_autofs_mount_reply (m, param->fail.token,
                                      param->fail.status < 0
                                      ? param->fail.status : -A_ENOENT,
                                      pgrp, 0);
    case AXON_AUTOFS_DEV_IOCTL_CATATONIC:
      return axon_autofs_mount_catatonic (m, pgrp, 1);
    case AXON_AUTOFS_DEV_IOCTL_TIMEOUT:
      /* Like Linux, this exchanges the expiry policy, it does not arm a
         timer or itself expire anything. EXPIRE remains a separate operation. */
      rc = enter (m);
      if (rc)
        return rc;
      mount_lock (m);
      {
        uint64_t previous = m->timeout_seconds;
        m->timeout_seconds = param->timeout.timeout;
        param->timeout.timeout = previous;
      }
      mount_unlock (m);
      leave (m);
      return 0;
    case AXON_AUTOFS_DEV_IOCTL_PROTOVER:
    case AXON_AUTOFS_DEV_IOCTL_PROTOSUBVER:
      rc = enter (m);
      if (rc)
        return rc;
      if (command == AXON_AUTOFS_DEV_IOCTL_PROTOVER)
        param->protover.version = 5;
      else
        param->protosubver.sub_version = 5;
      leave (m);
      return 0;
    default:
      /* Expiry and reconnection must not manufacture success. */
      return -A_EOPNOTSUPP;
    }
}

void
axon_autofs_mount_shutdown (struct axon_autofs_mount *m)
{
  if (!m)
    return;
  mount_lock (m);
  m->shutting_down = 1;
  m->ops.shutdown_wake (m->context);
  mount_unlock (m);
  axon_autofs_catatonic (&m->core);
}

int
axon_autofs_mount_destroy (struct axon_autofs_mount *m)
{
  struct fs_file *pipe;
  if (!m)
    return -A_EINVAL;
  mount_lock (m);
  if (!m->shutting_down || m->active || m->core.sending)
    {
      mount_unlock (m);
      return -A_EBUSY;
    }
  pipe = m->pipe;
  m->pipe = 0;
  mount_unlock (m);
  if (!pipe)
    return -A_EINVAL;
  fs_file_free (pipe);
  return 0;
}
#endif
