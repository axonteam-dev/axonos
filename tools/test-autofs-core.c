/* Host test: cc -std=c11 -Wall -Wextra -Werror -DAUTOFS_FS=1 -Iinc
   tools/test-autofs-core.c fs/virt/autofs.c fs/virt/autofs_proto.c -o test */
#include <autofs.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fixture
{
  struct axon_autofs *fs;
  axon_autofs_v5_packet_t last;
  int locked, sends, wakes, fail, reply_during_send;
};

static void lock (void *p) { struct fixture *f = p; assert (!f->locked); f->locked = 1; }
static void unlock (void *p) { struct fixture *f = p; assert (f->locked); f->locked = 0; }
static void wake (void *p, uint32_t id)
{
  struct fixture *f = p;
  assert (f->locked && id);
  f->wakes++;
}
static int send_packet (void *p, const axon_autofs_v5_packet_t *packet)
{
  struct fixture *f = p;
  assert (!f->locked);
  f->last = *packet;
  f->sends++;
  if (f->reply_during_send)
    assert (!axon_autofs_reply (f->fs, packet->wait_queue_token, 0));
  return f->fail ? -1 : 0;
}

int main (void)
{
  struct axon_autofs fs;
  struct axon_autofs_slot slots[2];
  struct fixture f = { .fs = &fs };
  struct axon_autofs_ops ops = { lock, unlock, wake, send_packet };
  uint32_t a, b, c;
  int status;
  assert (!axon_autofs_init (&fs, slots, 2, AXON_AUTOFS_INDIRECT, &ops, &f));
  assert (!axon_autofs_request (&fs, 0, 1, 2, 3, 4, 5, 6, "a/b", 3, &a));
  assert (f.sends == 1 && f.last.type == 3 && !strcmp (f.last.name, "a/b"));
  assert (!axon_autofs_request (&fs, 1, 1, 2, 3, 4, 5, 6, "a/b", 3, &b));
  assert (a == b && f.sends == 1);
  assert (axon_autofs_result (&fs, a, &status) == -11);
  assert (!axon_autofs_reply (&fs, a, -13));
  assert (axon_autofs_reply (&fs, a, 0) == -22);
  assert (!axon_autofs_result (&fs, b, &status) && status == -13);
  assert (!axon_autofs_put (&fs, a));
  assert (!axon_autofs_put (&fs, b));
  assert (axon_autofs_result (&fs, b, &status) == -22);
  f.reply_during_send = 1;
  assert (!axon_autofs_request (&fs, 1, 0, 0, 0, 0, 0, 0, "c", 1, &c));
  assert (!axon_autofs_result (&fs, c, &status) && !status);
  assert (!axon_autofs_put (&fs, c));
  f.reply_during_send = 0;
  f.fail = 1;
  assert (!axon_autofs_request (&fs, 0, 0, 0, 0, 0, 0, 0, "d", 1, &c));
  assert (!axon_autofs_result (&fs, c, &status) && status == -2);
  assert (axon_autofs_request (&fs, 0, 0, 0, 0, 0, 0, 0, "e", 1, &a) == -2);
  assert (!axon_autofs_put (&fs, c));
  assert (!axon_autofs_reconnect (&fs));
  assert (axon_autofs_reconnect (&fs) == -16);
  f.fail = 0;
  assert (!axon_autofs_request (&fs, 0, 0, 0, 0, 0, 0, 0, "e", 1, &a));
  assert (!axon_autofs_request (&fs, 0, 0, 0, 0, 0, 0, 0, "f", 1, &b));
  assert (axon_autofs_request (&fs, 0, 0, 0, 0, 0, 0, 0, "g", 1, &c) == -28);
  axon_autofs_catatonic (&fs);
  assert (!axon_autofs_result (&fs, a, &status) && status == -2);
  assert (!axon_autofs_result (&fs, b, &status) && status == -2);
  assert (!axon_autofs_put (&fs, a) && !axon_autofs_put (&fs, b));
  puts ("PASS: autofs request lifecycle");
  return 0;
}
