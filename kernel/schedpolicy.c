#include "types.h"
#include "param.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

extern struct proc proc[NPROC];

#if defined(SCHED_MLFQ)
#define RR_QUANTUM 5
#define AGING_TICKS 800

// Serialize choices across CPUs. Process metadata is still protected by p->lock.
static struct spinlock choice_lock;
static uint random_state = 1;
static int rr_cursor;
static uint64 wall_tick;
static uint64 enqueue_order;

struct candidate {
  int index;
  int burst;
  int confidence;
};

static void
record_entry(struct proc *p)
{
  p->entered_at = __atomic_load_n(&wall_tick, __ATOMIC_RELAXED);
  p->queue_order = __atomic_add_fetch(&enqueue_order, 1, __ATOMIC_RELAXED);
}

static int
draw(void)
{
  // The unsigned 32-bit LCG wraps modulo 2^32.
  random_state = 1664525U * random_state + 1013904223U;
  return random_state % 100;
}

void
policy_init(void)
{
  initlock(&choice_lock, "scheduler choice");
}

void
policy_new(struct proc *p)
{
  p->queue = 3;
  p->burst_time = 2;
  p->confidence = 50;
  p->wait_ticks = 0;
  p->slice_ticks = 0;
  p->entered_at = 0;
  p->queue_order = 0;
}

void
policy_ready(struct proc *p, uint64 floor)
{
  p->wait_ticks = 0;
  record_entry(p);
}

uint64
policy_floor(void)
{
  return 0;
}

struct proc *
policy_pick(void)
{
  acquire(&choice_lock);
  for (;;) {
    struct candidate sjf[NPROC];
    int nsjf = 0, index = -1, queue = 0;
    uint64 first_tick = 0, first_order = 0;
    int first_index = -1;

    for (int step = 0; step < NPROC; step++) {
      int i = (rr_cursor + step) % NPROC;
      struct proc *p = &proc[i];
      acquire(&p->lock);
      if (p->state == RUNNABLE) {
        if (p->queue == 1) {
          // Retain the selected process lock through the context switch.
          rr_cursor = (i + 1) % NPROC;
          release(&choice_lock);
          return p;
        }
        if (p->queue == 2) {
          struct candidate next = {i, p->burst_time, p->confidence};
          int pos = nsjf++;
          while (pos > 0 && sjf[pos - 1].burst > next.burst) {
            sjf[pos] = sjf[pos - 1];
            pos--;
          }
          sjf[pos] = next;
        } else if (first_index < 0 || p->entered_at < first_tick ||
                   (p->entered_at == first_tick && p->queue_order < first_order)) {
          first_tick = p->entered_at;
          first_order = p->queue_order;
          first_index = i;
        }
      }
      release(&p->lock);
    }

    if (nsjf) {
      int pos = 0;
      while (pos + 1 < nsjf && draw() > sjf[pos].confidence)
        pos++;
      index = sjf[pos].index;
      queue = 2;
    } else if (first_index >= 0) {
      index = first_index;
      queue = 3;
    }
    if (index < 0) {
      release(&choice_lock);
      return 0;
    }
    struct proc *p = &proc[index];
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue == queue) {
      release(&choice_lock);
      return p;
    }
    release(&p->lock);
  }
}

void
policy_age(void)
{
  // Only hart 0 calls this, once per global clock tick.
  __atomic_add_fetch(&wall_tick, 1, __ATOMIC_RELAXED);
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->queue > 1 &&
        ++p->wait_ticks >= AGING_TICKS) {
      p->queue--;
      p->wait_ticks = 0;
      record_entry(p);
#ifdef MLFQ_TRACE
      printk("mlfq: pid=%d promoted to queue=%d after %d ticks\n",
             p->pid, p->queue, AGING_TICKS);
#endif
    }
    release(&p->lock);
  }
}

void
policy_tick(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  int queue = p->queue;
  uint elapsed = ++p->slice_ticks;
  release(&p->lock);

  if (queue == 1 && elapsed >= RR_QUANTUM) {
#ifdef MLFQ_TRACE
    printk("mlfq: pid=%d RR quantum=%u\n", p->pid, elapsed);
#endif
    yield();
  } else if (queue == 2) {
    // At a timer boundary, let the higher-priority queue take over.
    for (struct proc *other = proc; other < &proc[NPROC]; other++) {
      acquire(&other->lock);
      int higher = other->state == RUNNABLE && other->queue == 1;
      release(&other->lock);
      if (higher) {
        yield();
        break;
      }
    }
  }
  // A running FCFS process keeps the CPU until it blocks or exits.
}

int
setburst(int burst, int confidence)
{
  if (burst <= 0 || confidence < 0 || confidence > 100)
    return -1;
  struct proc *p = myproc();
  acquire(&p->lock);
  p->burst_time = burst;
  p->confidence = confidence;
  release(&p->lock);
  return 0;
}

#else

void policy_init(void) {}
void policy_new(struct proc *p) {}
void policy_ready(struct proc *p, uint64 floor) {}
uint64 policy_floor(void) { return 0; }
void policy_age(void) {}
void policy_tick(void) { yield(); }
int setburst(int burst, int confidence) { return -1; }

#endif
