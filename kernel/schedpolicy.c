#include "types.h"
#include "param.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

extern struct proc proc[NPROC];

#define NICE_MIN (-20)
#define NICE_MAX 19

// Integer weights for the 40 nice levels, indexed from NICE_MIN.
static const uint nice_weights[] = {
  88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
  9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
  1024,  820,   655,   526,   423,   335,   272,   215,   172,   137,
  110,   87,    70,    56,    45,    36,    29,    23,    18,    15,
};

int
setnice(int pid, int nice)
{
  if (pid <= 0 || nice < NICE_MIN || nice > NICE_MAX)
    return -1;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
      p->nice = nice;
      p->weight = nice_weights[nice - NICE_MIN];
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

#if defined(SCHED_MLFQ)
#define RR_QUANTUM  5
#define AGING_TICKS 800

// Serialize choices across CPUs. Process metadata is still protected by p->lock.
static struct spinlock choice_lock;
static uint random_state = 1;
static int rr_cursor;
static uint64 wall_tick;
static uint64 enqueue_order;
static uint64 ready_version;

struct candidate {
  int index;
  int burst;
  int confidence;
#ifdef MLFQ_TRACE
  int pid;
#endif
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
  // Modulo 2^32 has a full period because the increment is odd
  // and the multiplier is 1 modulo 4.
  random_state = 1664525U * random_state + 1013904223U;
  return random_state % 100;
}

// Called with the process lock held after publishing a runnable change.
void
policy_publish(void)
{
  __atomic_add_fetch(&ready_version, 1, __ATOMIC_SEQ_CST);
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
    uint64 version = __atomic_load_n(&ready_version, __ATOMIC_SEQ_CST);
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
          if (version != __atomic_load_n(&ready_version, __ATOMIC_SEQ_CST)) {
            release(&p->lock);
            index = -2;
            break;
          }
          // Retain the selected process lock through the context switch.
          rr_cursor = (i + 1) % NPROC;
#ifdef MLFQ_TRACE
          if (p->wait_ticks > 0)
            printk("mlfq: rr pick pid=%d wait=%u\n", p->pid, p->wait_ticks);
#endif
          release(&choice_lock);
          return p;
        }
        if (p->queue == 2) {
          struct candidate next = {
            .index = i,
            .burst = p->burst_time,
            .confidence = p->confidence,
#ifdef MLFQ_TRACE
            .pid = p->pid,
#endif
          };
          int pos = nsjf++;
          while (pos > 0 && sjf[pos - 1].burst > next.burst) {
            sjf[pos] = sjf[pos - 1];
            pos--;
          }
          sjf[pos] = next;
        } else if (first_index < 0 || p->entered_at < first_tick ||
                   (p->entered_at == first_tick &&
                    p->queue_order < first_order)) {
          first_tick = p->entered_at;
          first_order = p->queue_order;
          first_index = i;
        }
      }
      release(&p->lock);
    }

    if (index == -2 ||
        version != __atomic_load_n(&ready_version, __ATOMIC_SEQ_CST))
      continue;

    if (nsjf) {
      int pos = 0;
      while (pos + 1 < nsjf) {
        int roll = draw();
#ifdef MLFQ_TRACE
        printk("mlfq: sjf pid=%d burst=%d confidence=%d draw=%d\n",
               sjf[pos].pid, sjf[pos].burst, sjf[pos].confidence, roll);
#endif
        if (roll <= sjf[pos].confidence)
          break;
        pos++;
      }
#ifdef MLFQ_TRACE
      printk("mlfq: sjf pick pid=%d fallback=%d\n", sjf[pos].pid,
             nsjf > 1 && pos + 1 == nsjf);
#endif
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
    if (p->state == RUNNABLE && p->queue == queue &&
        version == __atomic_load_n(&ready_version, __ATOMIC_SEQ_CST)) {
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
    if (p->state == RUNNABLE)
      p->wait_ticks++;
#ifdef MLFQ_TRACE
    if (p->state == RUNNABLE && p->queue > 1 &&
        p->wait_ticks == AGING_TICKS - 1)
      printk("mlfq: pid=%d queue=%d wait=%u\n", p->pid, p->queue,
             p->wait_ticks);
#endif
    if (p->state == RUNNABLE && p->queue > 1 && p->wait_ticks >= AGING_TICKS) {
      p->queue--;
      p->wait_ticks = 0;
      record_entry(p);
      policy_publish();
#ifdef MLFQ_TRACE
      printk("mlfq: pid=%d promoted to queue=%d after %d ticks\n", p->pid,
             p->queue, AGING_TICKS);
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

#elif defined(SCHED_CFS)

#define CFS_PERIOD     12
#define CFS_MIN_GRAN   2
#define VRUNTIME_SCALE 1000

static struct spinlock choice_lock;

void
policy_init(void)
{
  initlock(&choice_lock, "scheduler choice");
}

void
policy_new(struct proc *p)
{
}
void
policy_age(void)
{
}
void
policy_publish(void)
{
}
int
setburst(int burst, int confidence)
{
  return -1;
}

uint64
policy_floor(void)
{
  uint64 min = ~(uint64)0;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if ((p->state == RUNNABLE || p->state == RUNNING) && p->vruntime < min)
      min = p->vruntime;
    release(&p->lock);
  }
  return min == ~(uint64)0 ? 0 : min;
}

void
policy_ready(struct proc *p, uint64 floor)
{
  if (p->vruntime < floor)
    p->vruntime = floor;
}

struct proc *
policy_pick(void)
{
  acquire(&choice_lock);
  struct proc *best = 0;
  uint64 min = 0;
  uint total_weight = 0, selected_weight = 0;
  int first_pid = 0;

  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == RUNNABLE || p->state == RUNNING)
      total_weight += p->weight;
    if (p->state == RUNNABLE && (!best || p->vruntime < min ||
                                 (p->vruntime == min && p->pid < first_pid))) {
      best = p;
      min = p->vruntime;
      first_pid = p->pid;
      selected_weight = p->weight;
    }
    release(&p->lock);
  }
  if (best) {
    acquire(&best->lock);
    uint budget =
      (CFS_PERIOD * selected_weight + total_weight / 2) / total_weight;
    best->slice_budget = budget < CFS_MIN_GRAN ? CFS_MIN_GRAN : budget;
  }
  release(&choice_lock);
  return best;
}

void
policy_tick(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->vruntime += (uint64)1024 * VRUNTIME_SCALE / p->weight;
  int expired = ++p->slice_ticks >= p->slice_budget;
  release(&p->lock);
  if (expired)
    yield();
}

#else

void
policy_init(void)
{
}
void
policy_new(struct proc *p)
{
}
void
policy_ready(struct proc *p, uint64 floor)
{
}
void
policy_publish(void)
{
}
uint64
policy_floor(void)
{
  return 0;
}
void
policy_age(void)
{
}
void
policy_tick(void)
{
  yield();
}
int
setburst(int burst, int confidence)
{
  return -1;
}

#endif
