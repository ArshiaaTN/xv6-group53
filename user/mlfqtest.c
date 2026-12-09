#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

static struct pinfo entries[NPROC];

static void
check(int ok, const char *message)
{
  if (!ok) {
    fprintf(2, "mlfqtest: FAIL: %s\n", message);
    exit(1);
  }
}

static struct pinfo
lookup(int pid)
{
  int count = getprocs(entries, NPROC);
  for (int i = 0; i < count; i++)
    if (entries[i].pid == pid)
      return entries[i];
  check(0, "missing process");
  return (struct pinfo){0};
}

static void
work_until(int end)
{
  volatile uint work = 0;
  while (uptime() < end)
    for (int i = 0; i < 8192; i++)
      work++;
  (void)work;
}

struct observation {
  int id;
  int queue;
};

static void
scenario(int cpus, int duration, int expected_queue, int mixed)
{
  int ready[2], gate[2], done[2];
  int jobs[3];
  const int bursts[] = {7, 2, 4};
  const int confidence[] = {100, mixed ? 0 : 100, mixed ? 50 : 100};

  check(pipe(ready) == 0 && pipe(gate) == 0 && pipe(done) == 0, "pipe");
  for (int i = 0; i < 3; i++) {
    jobs[i] = fork();
    check(jobs[i] >= 0, "worker fork");
    if (jobs[i] == 0) {
      char byte = 0;
      close(ready[0]);
      close(gate[1]);
      close(done[0]);
      check(setburst(bursts[i], confidence[i]) == 0, "set worker burst");
      check(write(ready[1], &byte, 1) == 1, "ready signal");
      check(read(gate[0], &byte, 1) == 0, "start gate");
      struct observation result = {i, lookup(getpid()).queue};
      check(write(done[1], &result, sizeof(result)) == sizeof(result),
            "write result");
      if (result.queue == 1)
        work_until(uptime() + 20);
      if (i == 0 && !mixed) {
        exec("ps", (char *[]){"ps", 0});
        check(0, "exec ps");
      }
      exit(0);
    }
  }

  close(ready[1]);
  close(gate[0]);
  close(done[1]);
  for (int i = 0; i < 3; i++) {
    char byte;
    check(read(ready[0], &byte, 1) == 1, "worker ready");
  }
  close(ready[0]);
  for (int i = 0; i < 3; i++) {
    struct pinfo p = lookup(jobs[i]);
    check(p.queue == 3 && p.burst_time == bursts[i] &&
            p.confidence == confidence[i],
          "worker starts in FCFS with configured SJF parameters");
    check(p.wait_ticks == 0, "ready or sleeping worker has no aged wait");
  }
  printf("test workers queue=%d pids=%d,%d,%d\n", expected_queue, jobs[0],
         jobs[1], jobs[2]);

  int deadline = uptime() + duration;
  for (int i = 0; i < cpus; i++) {
    int pid = fork();
    check(pid >= 0, "blocker fork");
    if (pid == 0) {
      close(gate[1]);
      close(done[0]);
      work_until(deadline);
      exit(0);
    }
  }
  close(gate[1]);

  int observed = 0;
  int fcfs[] = {0, 1, 2};
  int sjf[] = {1, 2, 0};
  struct observation results[3];
  for (int i = 0; i < 3; i++) {
    struct observation result;
    check(read(done[0], &result, sizeof(result)) == sizeof(result),
          "read worker result");
    check(result.id >= 0 && result.id < 3 && !(observed & (1 << result.id)),
          "worker completed once");
    observed |= 1 << result.id;
    check(result.queue == expected_queue, "worker started in expected queue");
    if (cpus == 1 && expected_queue == 3)
      check(result.id == fcfs[i], "FCFS queue order");
    if (cpus == 1 && expected_queue == 2 && !mixed)
      check(result.id == sjf[i], "SJF burst order");
    results[i] = result;
  }
  close(done[0]);

  for (int i = 0; i < cpus + 3; i++) {
    int status;
    check(wait(&status) > 0 && status == 0, "worker exit");
  }
  for (int i = 0; i < 3; i++)
    printf("worker %d burst=%d queue=%d\n", results[i].id,
           bursts[results[i].id], results[i].queue);
}

static void
fcfs_reentry(void)
{
  int gate[2], order[2], status;
  check(pipe(gate) == 0 && pipe(order) == 0, "FCFS reentry pipes");
  int older = fork();
  check(older >= 0, "fork older");
  if (older == 0) {
    char byte;
    close(gate[1]);
    check(read(gate[0], &byte, 1) == 1, "wake older");
    check(write(order[1], "O", 1) == 1, "record older");
    exit(0);
  }
  close(gate[0]);
  for (int i = 0; i < 30 && lookup(older).state != SLEEPING; i++)
    pause(1);
  check(lookup(older).state == SLEEPING, "older entered sleep");
  int newer = fork();
  check(newer >= 0, "fork newer");
  if (newer == 0) {
    check(write(order[1], "N", 1) == 1, "record newer");
    exit(0);
  }
  check(newer > older, "newer PID");
  // The newer child inherits the write end, so wake the sleeper with a byte.
  check(write(gate[1], "w", 1) == 1, "requeue older after newer");
  close(gate[1]);
  close(order[1]);
  char first, second;
  check(read(order[0], &first, 1) == 1 && read(order[0], &second, 1) == 1 &&
          first == 'N' && second == 'O',
        "FCFS uses latest queue entry");
  close(order[0]);
  for (int i = 0; i < 2; i++)
    check(wait(&status) > 0 && status == 0, "FCFS reentry child exit");
  printf("FCFS reentry: newer PID %d ran before older PID %d\n", newer, older);
}

int
main(int argc, char **argv)
{
  int cpus = argc > 1 ? atoi(argv[1]) : 1;
  check(cpus >= 1 && cpus <= NCPU, "pass the boot CPU count");
  struct pinfo self = lookup(getpid());
  check(self.queue > 0, "boot with SCHEDULER=MLFQ");
  check(lookup(1).queue == 1 && lookup(self.ppid).queue == 1,
        "init and interactive shell start in queue 1");
  check(setburst(0, 50) == -1 && setburst(2, 101) == -1, "invalid SJF input");
  printf("FCFS (short wait)\n");
  scenario(cpus, 25, 3, 0);
  if (cpus == 1)
    fcfs_reentry();
  printf("SJF (one aging interval)\n");
  scenario(cpus, 850, 2, 0);
  if (cpus == 1) {
    printf("SJF (confidence 0, 50, 100)\n");
    scenario(cpus, 850, 2, 1);
  }

  int gate[2];
  check(pipe(gate) == 0, "sleep gate");
  int sleeper = fork();
  check(sleeper >= 0, "sleeper fork");
  if (sleeper == 0) {
    char byte;
    close(gate[1]);
    check(read(gate[0], &byte, 1) == 0, "wake long sleeper");
    exit(0);
  }
  close(gate[0]);
  for (int i = 0; i < 30 && lookup(sleeper).state != SLEEPING; i++)
    pause(1);
  check(lookup(sleeper).state == SLEEPING, "sleeper blocked");
  printf("RR (two aging intervals)\n");
  scenario(cpus, 1650, 1, 0);
  struct pinfo asleep = lookup(sleeper);
  check(asleep.state == SLEEPING && asleep.queue == 3 && asleep.wait_ticks == 0,
        "blocked process never ages");
  printf("sleeping worker stayed in queue 3 with wait=0\n");
  close(gate[1]);
  int status;
  check(wait(&status) == sleeper && status == 0, "sleeper exit");
  printf("mlfqtest: PASS\n");
  exit(0);
}
