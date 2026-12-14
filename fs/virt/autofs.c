/* Autofs v5 request core. VFS and userspace ioctl integration are separate. */
#include <autofs.h>
#include <string.h>

#if (defined(AUTOFS_FS) && AUTOFS_FS) || (defined(AUTOFS_PROTOCOL) && AUTOFS_PROTOCOL)

/* Linux errno values; the kernel does not provide a common errno header. */
#define AUTOFS_ENOENT 2
#define AUTOFS_EIO 5
#define AUTOFS_EAGAIN 11
#define AUTOFS_EBUSY 16
#define AUTOFS_EINVAL 22
#define AUTOFS_ENOSPC 28
#define AUTOFS_EOVERFLOW 75

static struct axon_autofs_slot *
find_token (struct axon_autofs *fs, uint32_t token)
{
  size_t i;
  for (i = 0; i < fs->capacity; i++)
    if (fs->slots[i].used && fs->slots[i].packet.wait_queue_token == token)
      return &fs->slots[i];
  return 0;
}

static void
finish (struct axon_autofs *fs, struct axon_autofs_slot *slot, int status)
{
  slot->status = status;
  slot->done = 1;
  fs->ops.wake (fs->context, slot->packet.wait_queue_token);
  if (!slot->users)
    slot->used = 0;
}

static void
catatonic_locked (struct axon_autofs *fs)
{
  size_t i;
  fs->catatonic = 1;
  for (i = 0; i < fs->capacity; i++)
    if (fs->slots[i].used && !fs->slots[i].done)
      finish (fs, &fs->slots[i], -AUTOFS_ENOENT);
}

int
axon_autofs_init (struct axon_autofs *fs, struct axon_autofs_slot *slots,
                  size_t capacity, unsigned int type,
                  const struct axon_autofs_ops *ops, void *context)
{
  if (!fs || !slots || !capacity || capacity > (size_t) -1 / sizeof (*slots)
      || capacity >= UINT32_MAX || !ops || !ops->lock || !ops->unlock
      || !ops->wake || !ops->send
      || (type != AXON_AUTOFS_INDIRECT && type != AXON_AUTOFS_DIRECT
          && type != AXON_AUTOFS_OFFSET))
    return -AUTOFS_EINVAL;
  memset (fs, 0, sizeof (*fs));
  memset (slots, 0, capacity * sizeof (*slots));
  fs->ops = *ops;
  fs->context = context;
  fs->slots = slots;
  fs->capacity = capacity;
  fs->type = type;
  fs->next_token = 1;
  return 0;
}

int
axon_autofs_request (struct axon_autofs *fs, int expire, uint32_t dev,
                     uint64_t ino, uint32_t uid, uint32_t gid, uint32_t pid,
                     uint32_t tgid, const char *name, size_t len,
                     uint32_t *token)
{
  struct axon_autofs_slot *slot = 0;
  axon_autofs_v5_packet_t packet;
  uint32_t id;
  size_t i;
  int type, rc;

  if (!fs || !token || (expire != 0 && expire != 1))
    return -AUTOFS_EINVAL;
  type = fs->type == AXON_AUTOFS_INDIRECT
    ? (expire ? AXON_AUTOFS_PTYPE_EXPIRE_INDIRECT : AXON_AUTOFS_PTYPE_MISSING_INDIRECT)
    : (expire ? AXON_AUTOFS_PTYPE_EXPIRE_DIRECT : AXON_AUTOFS_PTYPE_MISSING_DIRECT);
  if (axon_autofs_v5_packet_init (&packet, type, 1, dev, ino, uid, gid,
                                  pid, tgid, name, len))
    return -AUTOFS_EINVAL;

  fs->ops.lock (fs->context);
  if (fs->catatonic)
    {
      fs->ops.unlock (fs->context);
      return -AUTOFS_ENOENT;
    }
  for (i = 0; i < fs->capacity; i++)
    {
      struct axon_autofs_slot *p = &fs->slots[i];
      if (!p->used)
        slot = p;
      else if (!p->done && p->packet.len == len
               && !memcmp (p->packet.name, name, len))
        {
          if (p->users == UINT32_MAX)
            {
              fs->ops.unlock (fs->context);
              return -AUTOFS_EOVERFLOW;
            }
          p->users++;
          *token = p->packet.wait_queue_token;
          fs->ops.unlock (fs->context);
          return 0;
        }
    }
  if (!slot)
    {
      fs->ops.unlock (fs->context);
      return -AUTOFS_ENOSPC;
    }
  if (fs->sending == UINT32_MAX)
    {
      fs->ops.unlock (fs->context);
      return -AUTOFS_EOVERFLOW;
    }
  /* At most capacity tokens are occupied. */
  for (i = 0; i <= fs->capacity; i++)
    {
      id = fs->next_token++;
      if (!fs->next_token)
        fs->next_token = 1;
      if (id && !find_token (fs, id))
        break;
    }
  if (i > fs->capacity)
    {
      fs->ops.unlock (fs->context);
      return -AUTOFS_ENOSPC;
    }
  packet.wait_queue_token = id;
  slot->packet = packet;
  slot->used = 1;
  slot->done = 0;
  slot->users = 1;
  slot->status = -AUTOFS_EIO;
  fs->sending++;
  *token = id;
  fs->ops.unlock (fs->context);

  rc = fs->ops.send (fs->context, &packet);
  fs->ops.lock (fs->context);
  fs->sending--;
  if (rc)
    catatonic_locked (fs);
  fs->ops.unlock (fs->context);
  return 0;
}

int
axon_autofs_result_locked (struct axon_autofs *fs, uint32_t token, int *status)
{
  struct axon_autofs_slot *slot;
  if (!fs || !token || !status)
    return -AUTOFS_EINVAL;
  slot = find_token (fs, token);
  if (!slot || !slot->users)
    return -AUTOFS_EINVAL;
  if (!slot->done)
    return -AUTOFS_EAGAIN;
  *status = slot->status;
  return 0;
}

int
axon_autofs_result (struct axon_autofs *fs, uint32_t token, int *status)
{
  int rc;
  if (!fs)
    return -AUTOFS_EINVAL;
  fs->ops.lock (fs->context);
  rc = axon_autofs_result_locked (fs, token, status);
  fs->ops.unlock (fs->context);
  return rc;
}

int
axon_autofs_put (struct axon_autofs *fs, uint32_t token)
{
  struct axon_autofs_slot *slot;
  if (!fs || !token)
    return -AUTOFS_EINVAL;
  fs->ops.lock (fs->context);
  slot = find_token (fs, token);
  if (!slot || !slot->users)
    {
      fs->ops.unlock (fs->context);
      return -AUTOFS_EINVAL;
    }
  if (!--slot->users && slot->done)
    slot->used = 0;
  fs->ops.unlock (fs->context);
  return 0;
}

int
axon_autofs_reply (struct axon_autofs *fs, uint32_t token, int status)
{
  struct axon_autofs_slot *slot;
  if (!fs || !token)
    return -AUTOFS_EINVAL;
  fs->ops.lock (fs->context);
  slot = find_token (fs, token);
  if (!slot || slot->done)
    {
      fs->ops.unlock (fs->context);
      return -AUTOFS_EINVAL;
    }
  finish (fs, slot, status > 0 ? -AUTOFS_ENOENT : status);
  fs->ops.unlock (fs->context);
  return 0;
}

void
axon_autofs_catatonic (struct axon_autofs *fs)
{
  if (!fs)
    return;
  fs->ops.lock (fs->context);
  catatonic_locked (fs);
  fs->ops.unlock (fs->context);
}

int
axon_autofs_reconnect (struct axon_autofs *fs)
{
  int rc = 0;
  if (!fs)
    return -AUTOFS_EINVAL;
  fs->ops.lock (fs->context);
  if (!fs->catatonic || fs->sending)
    rc = -AUTOFS_EBUSY;
  else
    fs->catatonic = 0;
  fs->ops.unlock (fs->context);
  return rc;
}
#endif
