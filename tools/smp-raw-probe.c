/* Freestanding x86-64 guest probe: fork several CPU-bound processes.
   Build with -nostdlib -static -no-pie -fno-stack-protector -O2. */
typedef unsigned long u64;

static long
call4 (long number, long a, long b, long c, long d)
{
  register long r10 __asm__ ("r10") = d;
  long result;
  __asm__ volatile ("syscall" : "=a" (result)
                    : "a" (number), "D" (a), "S" (b), "d" (c), "r" (r10)
                    : "rcx", "r11", "memory");
  return result;
}

static void
write_text (const char *text, u64 length)
{
  (void) call4 (1, 1, (long) text, (long) length, 0);
}

#define SAY(text) write_text (text, sizeof (text) - 1)

static void
exit_process (int status)
{
  (void) call4 (60, status, 0, 0, 0);
  for (;;)
    __asm__ volatile ("pause");
}

void
_start (void)
{
  long children[4];
  int i;

  SAY ("SMP_RAW_START\n");
  for (i = 0; i < 4; i++)
    {
      long pid = call4 (57, 0, 0, 0, 0); /* fork */
      if (pid < 0)
        {
          SAY ("SMP_RAW_FORK_FAILED\n");
          exit_process (1);
        }
      if (pid == 0)
        {
          volatile u64 total = 0;
          for (unsigned long j = 0; j < 100000; j++)
            {
              total += j;
              if (!(j & 4095))
                (void) call4 (24, 0, 0, 0, 0); /* sched_yield */
            }
          if (total != 4999950000UL)
            exit_process (2);
          SAY ("SMP_RAW_CHILD_DONE\n");
          exit_process (0);
        }
      children[i] = pid;
    }
  for (i = 0; i < 4; i++)
    {
      int status = 0;
      long result;
      do
        result = call4 (61, children[i], (long) &status, 0, 0); /* wait4 */
      while (result == -4);
      if (result != children[i] || status != 0)
        {
          SAY ("SMP_RAW_WAIT_FAILED\n");
          exit_process (3);
        }
    }
  SAY ("SMP_RAW_PASS\n");
  exit_process (0);
}
