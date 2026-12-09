#include "kernel/types.h"
#include "kernel/param.h"
#include "kernel/pinfo.h"
#include "user/user.h"

static struct pinfo entries[NPROC + 1];

static void
check(int condition, const char *message)
{
  if (!condition) {
    fprintf(2, "getprocstest: FAIL: %s\n", message);
    exit(1);
  }
}

int
main(void)
{
  int gate[2], children[3], count, sleeping = 0;
  int parent = getpid();

  check(pipe(gate) == 0, "pipe");
  for (int i = 0; i < 3; i++) {
    children[i] = fork();
    check(children[i] >= 0, "fork");
    if (children[i] == 0) {
      char byte;
      close(gate[1]);
      read(gate[0], &byte, 1);
      exit(0);
    }
  }
  close(gate[0]);

  for (int attempt = 0; attempt < 30 && sleeping != 3; attempt++) {
    count = getprocs(entries, NPROC + 1);
    check(count >= 5 && count <= NPROC, "large max");
    int init_found = 0;
    sleeping = 0;
    for (int i = 0; i < count; i++) {
      struct pinfo *p = &entries[i];
      check(p->state != UNUSED, "unused entry");
      if (p->pid == 1) {
        check(p->ppid == 0 && strcmp(p->name, "init") == 0, "init record");
        init_found = 1;
      }
      for (int j = 0; j < 3; j++) {
        if (p->pid == children[j]) {
          check(p->ppid == parent && p->sz > 0, "child record");
          sleeping += p->state == SLEEPING;
        }
      }
    }
    check(init_found, "init present");
    if (sleeping < 3)
      pause(1);
  }
  check(sleeping == 3, "sleeping children present");

  entries[1].pid = -123;
  check(getprocs(entries, 1) == 1 && entries[1].pid == -123, "max bound");
  check(getprocs(entries, 0) == 0, "empty request");
  check(getprocs(entries, -1) == -1, "negative max");
  check(getprocs(0, 1) == -1, "null pointer");
  check(getprocs((struct pinfo *)~(uint64)0, 1) == -1, "invalid address");
  char *end = sbrk(0);
  check(sbrk(4096) == end, "allocate range test page");
  unsigned char *partial =
    (unsigned char *)end + 4096 - sizeof(struct pinfo) / 2;
  *partial = 0xa5;
  check(getprocs((struct pinfo *)partial, 1) == -1 && *partial == 0xa5,
        "partial buffer fails without writing the valid prefix");
  check(sbrk(-4096) != SBRK_ERROR, "release range test page");

  int ps = fork();
  check(ps >= 0, "fork ps");
  if (ps == 0) {
    exec("ps", (char *[]){"ps", 0});
    exit(1);
  }
  int status;
  check(wait(&status) == ps && status == 0, "running ps");
  close(gate[1]);
  for (int i = 0; i < 3; i++)
    check(wait(&status) > 0 && status == 0, "reap children");
  printf("getprocstest: PASS\n");
  exit(0);
}
