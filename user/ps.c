#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

static struct pinfo entries[NPROC];

int
main(void)
{
  static const char *states[] = {
    [UNUSED] = "UNUSED",
    [USED] = "USED",
    [SLEEPING] = "SLEEPING",
    [RUNNABLE] = "RUNNABLE",
    [RUNNING] = "RUNNING",
    [ZOMBIE] = "ZOMBIE",
  };
  int count = getprocs(entries, NPROC);
  if (count < 0) {
    fprintf(2, "ps: getprocs failed\n");
    exit(1);
  }

  int mlfq = count > 0 && entries[0].queue > 0;
  printf("PID PPID STATE SIZE NAME");
  if (mlfq)
    printf(" QUEUE WAIT BURST CONFIDENCE");
  printf("\n");
  for (int i = 0; i < count; i++) {
    struct pinfo *p = &entries[i];
    const char *state = p->state >= UNUSED && p->state <= ZOMBIE
                          ? states[p->state] : "?";
    printf("%d %d %s %lu %s", p->pid, p->ppid, state, p->sz, p->name);
    if (mlfq)
      printf(" %d %u %d %d", p->queue, p->wait_ticks, p->burst_time,
             p->confidence);
    printf("\n");
  }
  exit(0);
}
