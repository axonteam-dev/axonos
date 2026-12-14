/* Host-only concurrency test for the autofs request core. */
#include <autofs.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

#define CLIENTS 16

struct fixture
{
  struct axon_autofs fs;
  struct axon_autofs_slot slots[4];
  pthread_mutex_t core_lock;
  pthread_mutex_t send_lock;
  pthread_cond_t send_cond;
  int sending;
  int release_send;
  int sends;
  int wakes;
};

struct client
{
  struct fixture *fixture;
  uint32_t token;
  int result;
};

static void
lock_core (void *opaque)
{
  struct fixture *f = opaque;
  assert (pthread_mutex_lock (&f->core_lock) == 0);
}

static void
unlock_core (void *opaque)
{
  struct fixture *f = opaque;
  assert (pthread_mutex_unlock (&f->core_lock) == 0);
}

static void
wake_token (void *opaque, uint32_t token)
{
  struct fixture *f = opaque;
  assert (token != 0);
  f->wakes++;
}

static int
send_packet (void *opaque, const axon_autofs_v5_packet_t *packet)
{
  struct fixture *f = opaque;
  assert (packet->wait_queue_token != 0);
  assert (pthread_mutex_lock (&f->send_lock) == 0);
  f->sends++;
  f->sending = 1;
  assert (pthread_cond_broadcast (&f->send_cond) == 0);
  while (!f->release_send)
    assert (pthread_cond_wait (&f->send_cond, &f->send_lock) == 0);
  assert (pthread_mutex_unlock (&f->send_lock) == 0);
  return 0;
}

static void *
request (void *opaque)
{
  struct client *client = opaque;
  client->result = axon_autofs_request (&client->fixture->fs, 0, 0, 1,
                                        0, 0, 1, 1, "key", 3,
                                        &client->token);
  return NULL;
}

int
main (void)
{
  struct fixture f = { .core_lock = PTHREAD_MUTEX_INITIALIZER,
                       .send_lock = PTHREAD_MUTEX_INITIALIZER,
                       .send_cond = PTHREAD_COND_INITIALIZER };
  struct axon_autofs_ops ops = { lock_core, unlock_core, wake_token, send_packet };
  struct client clients[CLIENTS];
  pthread_t threads[CLIENTS];
  int status;
  int i;

  assert (axon_autofs_init (&f.fs, f.slots, 4, AXON_AUTOFS_DIRECT,
                            &ops, &f) == 0);
  for (i = 0; i < CLIENTS; i++)
    clients[i] = (struct client) { .fixture = &f };

  assert (pthread_create (&threads[0], NULL, request, &clients[0]) == 0);
  assert (pthread_mutex_lock (&f.send_lock) == 0);
  while (!f.sending)
    assert (pthread_cond_wait (&f.send_cond, &f.send_lock) == 0);
  assert (pthread_mutex_unlock (&f.send_lock) == 0);

  for (i = 1; i < CLIENTS; i++)
    assert (pthread_create (&threads[i], NULL, request, &clients[i]) == 0);
  for (i = 1; i < CLIENTS; i++)
    {
      assert (pthread_join (threads[i], NULL) == 0);
      assert (clients[i].result == 0);
    }
  assert (pthread_mutex_lock (&f.send_lock) == 0);
  assert (f.sends == 1);
  f.release_send = 1;
  assert (pthread_cond_broadcast (&f.send_cond) == 0);
  assert (pthread_mutex_unlock (&f.send_lock) == 0);
  assert (pthread_join (threads[0], NULL) == 0);
  assert (clients[0].result == 0);

  assert (axon_autofs_reply (&f.fs, clients[0].token, -13) == 0);
  assert (f.wakes == 1);
  for (i = 0; i < CLIENTS; i++)
    {
      assert (clients[i].token == clients[0].token);
      assert (axon_autofs_result (&f.fs, clients[i].token, &status) == 0);
      assert (status == -13);
      assert (axon_autofs_put (&f.fs, clients[i].token) == 0);
    }
  /* Teardown racing a send must wake the request and cannot reconnect while
     a callback still uses the old pipe. */
  assert (pthread_mutex_lock (&f.send_lock) == 0);
  f.sending = 0;
  f.release_send = 0;
  assert (pthread_mutex_unlock (&f.send_lock) == 0);
  assert (pthread_create (&threads[0], NULL, request, &clients[0]) == 0);
  assert (pthread_mutex_lock (&f.send_lock) == 0);
  while (!f.sending)
    assert (pthread_cond_wait (&f.send_cond, &f.send_lock) == 0);
  assert (pthread_mutex_unlock (&f.send_lock) == 0);
  axon_autofs_catatonic (&f.fs);
  assert (axon_autofs_reconnect (&f.fs) == -16);
  assert (axon_autofs_result (&f.fs, clients[0].token, &status) == 0);
  assert (status == -2);
  assert (pthread_mutex_lock (&f.send_lock) == 0);
  f.release_send = 1;
  assert (pthread_cond_broadcast (&f.send_cond) == 0);
  assert (pthread_mutex_unlock (&f.send_lock) == 0);
  assert (pthread_join (threads[0], NULL) == 0);
  assert (axon_autofs_put (&f.fs, clients[0].token) == 0);
  assert (axon_autofs_reconnect (&f.fs) == 0);
  puts ("PASS: concurrent autofs request coalescing and failure");
  return 0;
}
