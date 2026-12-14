#ifndef AXON_AUTOFS_H
#define AXON_AUTOFS_H

#include <autofs_proto.h>

/* Protocol core, not a filesystem driver. All errors are negative Linux errno. */
#define AXON_AUTOFS_INDIRECT 1
#define AXON_AUTOFS_DIRECT 2
#define AXON_AUTOFS_OFFSET 4

struct axon_autofs_slot
{
  axon_autofs_v5_packet_t packet;
  uint32_t users;
  int status;
  int used;
  int done;
};

/* lock/unlock protect every core field and must be shared by the wait
   implementation. wake runs under that lock and must not block or reenter.
   send runs without the lock, and must atomically write a complete packet
   to a retained daemon pipe: return 0 only for a full write, negative on
   failure. It must not raise SIGPIPE in the triggering process. */
struct axon_autofs_ops
{
  void (*lock) (void *);
  void (*unlock) (void *);
  void (*wake) (void *, uint32_t);
  int (*send) (void *, const axon_autofs_v5_packet_t *);
};

struct axon_autofs
{
  struct axon_autofs_ops ops;
  void *context;
  struct axon_autofs_slot *slots;
  size_t capacity;
  uint32_t next_token;
  unsigned int sending;
  unsigned int type;
  int catatonic;
};

/* Caller owns mount and slots, keeps them alive until all calls and sends
   have finished, and serializes initialization/destruction externally. */
int axon_autofs_init (struct axon_autofs *, struct axon_autofs_slot *, size_t,
                      unsigned int, const struct axon_autofs_ops *, void *);
/* Starts or joins a request. On success each caller owns one token reference,
   including when sending failed; observe its status and then put it. The name
   is the Linux relative dentry path, or the direct-root dummy name. */
int axon_autofs_request (struct axon_autofs *, int, uint32_t, uint64_t,
                         uint32_t, uint32_t, uint32_t, uint32_t,
                         const char *, size_t, uint32_t *);
/* 0 means completed (status returned), -EAGAIN means still pending. For
   sleep, check and enqueue atomically under the same lock used by wake;
   a plain check followed by sleep loses wakeups. */
int axon_autofs_result (struct axon_autofs *, uint32_t, int *);
/* Same check with the core lock already held, for atomic wait enqueue. */
int axon_autofs_result_locked (struct axon_autofs *, uint32_t, int *);
int axon_autofs_put (struct axon_autofs *, uint32_t);
/* READY: status 0. FAIL: pass a negative errno, or -ENOENT is used. */
int axon_autofs_reply (struct axon_autofs *, uint32_t, int);
void axon_autofs_catatonic (struct axon_autofs *);
/* Install/retain the new pipe before calling; only allowed in catatonic
   state with no send callback in flight. Completed references may remain. */
int axon_autofs_reconnect (struct axon_autofs *);

#endif
