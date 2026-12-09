#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

static void
check(int ok, const char *message)
{
  if (!ok) {
    fprintf(2, "cfstest: FAIL: %s\n", message);
    exit(1);
  }
}

struct result {
  int index;
  uint64 iterations;
};

struct smp_result {
  int index;
  uint ticks;
};

static struct pinfo
lookup(int pid)
{
  static struct pinfo entries[NPROC];
  int count = getprocs(entries, NPROC);
  for (int i = 0; i < count; i++)
    if (entries[i].pid == pid)
      return entries[i];
  check(0, "missing process");
  return (struct pinfo){0};
}

static void
placement_and_tie(void)
{
  int hold_slot[2], gate[2], order[2], status;
  check(pipe(hold_slot) == 0 && pipe(gate) == 0 && pipe(order) == 0,
        "placement pipes");
  int placeholder = fork();
  check(placeholder >= 0, "reserve earlier process slot");
  if (placeholder == 0) {
    char byte;
    close(hold_slot[1]);
    read(hold_slot[0], &byte, 1);
    exit(0);
  }
  close(hold_slot[0]);
  int older = fork();
  check(older >= 0, "fork sleeper");
  if (older == 0) {
    char byte;
    close(gate[1]);
    close(hold_slot[1]);
    check(read(gate[0], &byte, 1) == 0, "wake gate");
    int pid = getpid();
    check(write(order[1], &pid, sizeof(pid)) == sizeof(pid), "record older");
    exit(0);
  }
  close(hold_slot[1]);
  close(gate[0]);
  check(wait(&status) == placeholder && status == 0, "free earlier slot");
  for (int i = 0; i < 30 && lookup(older).state != SLEEPING; i++)
    pause(1);
  struct pinfo asleep = lookup(older);
  check(asleep.state == SLEEPING, "older process asleep");

  int end = uptime() + 30;
  volatile uint work = 0;
  while (uptime() < end)
    for (int i = 0; i < 8192; i++)
      work++;
  (void)work;

  uint64 floor = lookup(getpid()).vruntime;
  check(floor > asleep.vruntime, "running process advanced beyond sleeper");
  close(gate[1]);
  int newer = fork();
  check(newer >= 0, "fork newer into earlier slot");
  if (newer == 0) {
    int pid = getpid();
    check(write(order[1], &pid, sizeof(pid)) == sizeof(pid), "record newer");
    exit(0);
  }
  check(newer > older, "newer PID");
  close(order[1]);
  uint64 woke = lookup(older).vruntime;
  uint64 born = lookup(newer).vruntime;
  check(woke >= floor && born >= floor, "wakeup and fork get CFS floor");
  check(woke == born, "contenders have equal virtual runtime");
  int first, second;
  check(read(order[0], &first, sizeof(first)) == sizeof(first) &&
          read(order[0], &second, sizeof(second)) == sizeof(second),
        "CFS order");
  check(first == older && second == newer, "equal vruntime uses lower PID");
  close(order[0]);
  for (int i = 0; i < 2; i++)
    check(wait(&status) > 0 && status == 0, "placement child exit");
  printf(
    "CFS placement: old=%lu floor=%lu woke=%lu fork=%lu; tie=%d before %d\n",
    asleep.vruntime, floor, woke, born, first, second);
}

static void
multicore(int cpus)
{
  int workers = 2 * cpus;
  int gate[2], ready[2], done[2], deadlines[2 * NCPU];
  uint completed = 0;
  uint64 total_ticks = 0;
  const int duration = 100;

  check(pipe(gate) == 0 && pipe(ready) == 0 && pipe(done) == 0, "SMP pipes");
  for (int i = 0; i < workers; i++) {
    int pid = fork();
    check(pid >= 0, "SMP worker fork");
    if (pid == 0) {
      char byte = 0;
      int end;
      close(gate[1]);
      close(ready[0]);
      close(done[0]);
      check(write(ready[1], &byte, 1) == 1, "SMP worker ready");
      close(ready[1]);
      check(read(gate[0], &end, sizeof(end)) == sizeof(end), "SMP deadline");
      close(gate[0]);

      int self = getpid();
      uint64 start = lookup(self).vruntime;
      volatile uint work = 0;
      while (uptime() < end)
        for (int j = 0; j < 8192; j++)
          work++;
      (void)work;
      uint64 finish = lookup(self).vruntime;
      check(finish > start, "SMP worker advanced vruntime");
      // Workers keep nice=0, so 1000 units of vruntime equal one CPU tick.
      struct smp_result sample = {i, (finish - start) / 1000};
      check(write(done[1], &sample, sizeof(sample)) == sizeof(sample),
            "SMP result");
      exit(0);
    }
  }
  close(gate[0]);
  close(ready[1]);
  close(done[1]);
  for (int i = 0; i < workers; i++) {
    char byte;
    check(read(ready[0], &byte, 1) == 1, "SMP ready signal");
  }
  close(ready[0]);
  int end = uptime() + duration;
  for (int i = 0; i < workers; i++)
    deadlines[i] = end;
  int bytes = workers * sizeof(deadlines[0]);
  check(write(gate[1], deadlines, bytes) == bytes, "release SMP workers");
  close(gate[1]);

  for (int i = 0; i < workers; i++) {
    struct smp_result sample;
    check(read(done[0], &sample, sizeof(sample)) == sizeof(sample),
          "read SMP result");
    check(sample.index >= 0 && sample.index < workers &&
            !(completed & (1U << sample.index)) && sample.ticks > 0,
          "each SMP worker made progress exactly once");
    completed |= 1U << sample.index;
    total_ticks += sample.ticks;
  }
  close(done[0]);
  for (int i = 0; i < workers; i++) {
    int status;
    check(wait(&status) > 0 && status == 0, "SMP worker exit");
  }
  printf("CFS SMP: %d workers, %lu CPU ticks in %d wall ticks\n", workers,
         total_ticks, duration);
  check(total_ticks > duration * 3 / 2, "workers used more than one CPU");
  printf("cfstest smp: PASS\n");
}

int
main(int argc, char **argv)
{
  if (argc == 3 && strcmp(argv[1], "smp") == 0) {
    int cpus = atoi(argv[2]);
    check(cpus >= 2 && cpus <= NCPU, "usage: cfstest smp CPUS (at least 2)");
    multicore(cpus);
    exit(0);
  }
  check(argc <= 2 && (argc == 1 || strcmp(argv[1], "rr") == 0),
        "usage: cfstest [rr | smp CPUS]");
  int rr = argc == 2;
  int pid = getpid();
  check(setnice(0, 0) == -1 && setnice(2147483647, 0) == -1 &&
          setnice(pid, -21) == -1 && setnice(pid, 20) == -1,
        "invalid setnice");
  check(setnice(pid, -20) == 0 && setnice(pid, 19) == 0 && setnice(pid, 0) == 0,
        "valid nice endpoints");
  if (!rr)
    placement_and_tie();

  int gate[2], ready[2], done[2];
  const int values[] = {0, 5};
  check(pipe(gate) == 0 && pipe(ready) == 0 && pipe(done) == 0, "pipe");
  for (int i = 0; i < 2; i++) {
    int child = fork();
    check(child >= 0, "fork");
    if (child == 0) {
      char byte = 0;
      int end;
      close(gate[1]);
      close(ready[0]);
      close(done[0]);
      check(setnice(getpid(), values[i]) == 0, "set child nice");
      check(write(ready[1], &byte, 1) == 1, "ready signal");
      check(read(gate[0], &end, sizeof(end)) == sizeof(end), "deadline");
      volatile uint64 iterations = 0;
      while (uptime() < end)
        for (int j = 0; j < 8192; j++)
          iterations++;
      struct result sample = {i, iterations};
      check(write(done[1], &sample, sizeof(sample)) == sizeof(sample),
            "result");
      exit(0);
    }
  }
  close(gate[0]);
  close(ready[1]);
  close(done[1]);
  char ready_byte;
  for (int i = 0; i < 2; i++)
    check(read(ready[0], &ready_byte, 1) == 1, "child ready");
  close(ready[0]);
  int end = uptime() + 240;
  int deadlines[] = {end, end};
  check(write(gate[1], deadlines, sizeof(deadlines)) == sizeof(deadlines),
        "release children");
  close(gate[1]);

  uint64 counts[2] = {0, 0};
  for (int i = 0; i < 2; i++) {
    struct result sample;
    check(read(done[0], &sample, sizeof(sample)) == sizeof(sample),
          "read sample");
    check(sample.index >= 0 && sample.index < 2 && counts[sample.index] == 0,
          "distinct worker sample");
    counts[sample.index] = sample.iterations;
    int status;
    check(wait(&status) > 0 && status == 0, "child exit");
  }
  close(done[0]);
  check(counts[0] > 0 && counts[1] > 0, "both children received CPU time");

  uint64 ratio = (100 * counts[0] + counts[1] / 2) / counts[1];
  printf("nice=0: %lu iterations; nice=5: %lu iterations\n", counts[0],
         counts[1]);
  printf("%s ratio x100: %lu (expected about %d)\n", rr ? "RR" : "CFS", ratio,
         rr ? 100 : 306);
  check(rr ? (ratio >= 80 && ratio <= 125) : (ratio >= 250 && ratio <= 370),
        "weighted share; boot with one CPU and the matching scheduler");
  printf("cfstest: PASS\n");
  exit(0);
}
