#include "kernel/types.h"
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

int
main(int argc, char **argv)
{
  check(argc <= 2 && (argc == 1 || strcmp(argv[1], "rr") == 0),
        "usage: cfstest [rr]");
  int rr = argc == 2;
  int pid = getpid();
  check(setnice(0, 0) == -1 && setnice(2147483647, 0) == -1 &&
        setnice(pid, -21) == -1 && setnice(pid, 20) == -1, "invalid setnice");
  check(setnice(pid, -20) == 0 && setnice(pid, 19) == 0 &&
        setnice(pid, 0) == 0, "valid nice endpoints");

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
      check(write(done[1], &sample, sizeof(sample)) == sizeof(sample), "result");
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
    check(read(done[0], &sample, sizeof(sample)) == sizeof(sample), "read sample");
    check(sample.index >= 0 && sample.index < 2 && counts[sample.index] == 0,
          "distinct worker sample");
    counts[sample.index] = sample.iterations;
    int status;
    check(wait(&status) > 0 && status == 0, "child exit");
  }
  close(done[0]);
  check(counts[0] > 0 && counts[1] > 0, "both children received CPU time");

  uint64 ratio = (100 * counts[0] + counts[1] / 2) / counts[1];
  printf("nice=0: %lu iterations; nice=5: %lu iterations\n", counts[0], counts[1]);
  printf("%s ratio x100: %lu (expected about %d)\n",
         rr ? "RR" : "CFS", ratio, rr ? 100 : 306);
  check(rr ? (ratio >= 80 && ratio <= 125) : (ratio >= 250 && ratio <= 370),
        "weighted share; boot with one CPU and the matching scheduler");
  printf("cfstest: PASS\n");
  exit(0);
}
