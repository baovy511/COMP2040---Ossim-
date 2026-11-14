/* CPU scheduling policies. See README.md for deterministic conventions. */
#include <string.h>
#include "sched.h"
#include "queue.h"

scheduler_t *sched = NULL;

/* FCFS */
static queue_t fcfs_q;

static void   fcfs_init(void)                { q_init(&fcfs_q); }
static void   fcfs_enqueue(pcb_t *p)         { q_push(&fcfs_q, p); }
static bool   fcfs_should_preempt(pcb_t *r)  { (void)r; return false; }
static pcb_t *fcfs_pick(void)                { return q_pop(&fcfs_q); }
static void   fcfs_on_dispatch(pcb_t *p)     { (void)p; }
static void   fcfs_on_tick(pcb_t *r)         { (void)r; }
static int    fcfs_ready_count(void)         { return q_size(&fcfs_q); }

static scheduler_t sched_fcfs = {
    "fcfs", fcfs_init, fcfs_enqueue, fcfs_should_preempt, fcfs_pick,
    fcfs_on_dispatch, fcfs_on_tick, fcfs_ready_count
};

/* RR */
static queue_t rr_q;

static void   rr_init(void)            { q_init(&rr_q); }
static void   rr_enqueue(pcb_t *p)     { q_push(&rr_q, p); }
static pcb_t *rr_pick(void)            { return q_pop(&rr_q); }
static void   rr_on_dispatch(pcb_t *p) { p->quantum_used = 0; }
static void   rr_on_tick(pcb_t *r)     { r->quantum_used++; }
static int    rr_ready_count(void)     { return q_size(&rr_q); }

/* Preempt when the quantum is used up and someone else is ready. If nobody
 * is ready, the process keeps the CPU and starts a new quantum, so a process
 * that arrives later waits until that quantum is over. */
static bool rr_should_preempt(pcb_t *r)
{
    if (r->quantum_used < cfg.quantum) return false;
    r->quantum_used = 0;
    return !q_empty(&rr_q);
}

static scheduler_t sched_rr = {
    "rr", rr_init, rr_enqueue, rr_should_preempt, rr_pick,
    rr_on_dispatch, rr_on_tick, rr_ready_count
};

/* SJF and SRTF: q_pop_min preserves ready-queue FIFO order on ties. */
static queue_t sjf_q, srtf_q;
static int burst_key(const pcb_t *p) { return proc_burst_remaining(p); }
static void sjf_init(void) { q_init(&sjf_q); }
static void sjf_enqueue(pcb_t *p) { q_push(&sjf_q, p); }
static pcb_t *sjf_pick(void) { return q_pop_min(&sjf_q, burst_key); }
static int sjf_count(void) { return q_size(&sjf_q); }
static scheduler_t sched_sjf = {
    "sjf", sjf_init, sjf_enqueue, fcfs_should_preempt, sjf_pick,
    fcfs_on_dispatch, fcfs_on_tick, sjf_count
};

static void srtf_init(void) { q_init(&srtf_q); }
static void srtf_enqueue(pcb_t *p) { q_push(&srtf_q, p); }
static pcb_t *srtf_pick(void) { return q_pop_min(&srtf_q, burst_key); }
static bool srtf_preempt(pcb_t *r)
{
    return !q_empty(&srtf_q) && q_min_key(&srtf_q, burst_key) < burst_key(r);
}
static int srtf_count(void) { return q_size(&srtf_q); }
static scheduler_t sched_srtf = {
    "srtf", srtf_init, srtf_enqueue, srtf_preempt, srtf_pick,
    fcfs_on_dispatch, fcfs_on_tick, srtf_count
};

/* Priority: FIFO selection within each priority, quantum rotation only
 * among equals. A higher-priority arrival preempts before this tick. */
static queue_t prio_q;
static int priority_key(const pcb_t *p) { return p->priority; }
static void prio_init(void) { q_init(&prio_q); }
static void prio_enqueue(pcb_t *p) { q_push(&prio_q, p); }
static pcb_t *prio_pick(void) { return q_pop_min(&prio_q, priority_key); }
static int prio_count(void) { return q_size(&prio_q); }
static bool prio_preempt(pcb_t *r)
{
    if (!q_empty(&prio_q) && q_min_key(&prio_q, priority_key) < r->priority)
        return true;
    if (r->quantum_used < cfg.quantum) return false;
    r->quantum_used = 0;
    return !q_empty(&prio_q) && q_min_key(&prio_q, priority_key) == r->priority;
}
static scheduler_t sched_prio = {
    "prio", prio_init, prio_enqueue, prio_preempt, prio_pick,
    rr_on_dispatch, rr_on_tick, prio_count
};

/* MLFQ: unfinished allotments survive higher-level preemption; a blocked
 * process starts a new allotment at the same level when it wakes. */
static queue_t mlfq_q[3];
static bool mlfq_expired[MAX_PROCS + 1], mlfq_preempted[MAX_PROCS + 1];
static void mlfq_init(void)
{
    for (int i = 0; i < 3; i++) q_init(&mlfq_q[i]);
    memset(mlfq_expired, 0, sizeof(mlfq_expired));
    memset(mlfq_preempted, 0, sizeof(mlfq_preempted));
}
static void mlfq_enqueue(pcb_t *p)
{
    if (!mlfq_preempted[p->pid]) {
        p->quantum_used = 0;
        mlfq_expired[p->pid] = false;
    }
    mlfq_preempted[p->pid] = false;
    q_push(&mlfq_q[p->level], p);
}
static int mlfq_count(void)
{
    return q_size(&mlfq_q[0]) + q_size(&mlfq_q[1]) + q_size(&mlfq_q[2]);
}
static pcb_t *mlfq_pick(void)
{
    for (int i = 0; i < 3; i++) if (!q_empty(&mlfq_q[i])) return q_pop(&mlfq_q[i]);
    return NULL;
}
static void mlfq_dispatch(pcb_t *p) { mlfq_expired[p->pid] = false; }
static void mlfq_tick(pcb_t *p)
{
    p->quantum_used++;
    if ((long)p->quantum_used >= (long)cfg.quantum * (1 << p->level)) {
        if (p->level < 2) p->level++;
        p->quantum_used = 0;
        mlfq_expired[p->pid] = true;
        trace("MLFQ P%d exhausted allotment, level=%d", p->pid, p->level);
    }
}
static bool mlfq_preempt(pcb_t *p)
{
    bool change = false;
    for (int i = 0; i < p->level; i++) if (!q_empty(&mlfq_q[i])) change = true;
    if (mlfq_expired[p->pid] && !q_empty(&mlfq_q[p->level])) change = true;
    mlfq_expired[p->pid] = false;
    if (change) mlfq_preempted[p->pid] = true;
    return change;
}
static scheduler_t sched_mlfq = {
    "mlfq", mlfq_init, mlfq_enqueue, mlfq_preempt, mlfq_pick,
    mlfq_dispatch, mlfq_tick, mlfq_count
};

/* This hook runs even when the CPU is idle, unlike should_preempt(). */
void sched_before_tick(pcb_t *r)
{
    if (sched != &sched_mlfq || now == 0 || now % 20 != 0) return;
    queue_t boosted;
    q_init(&boosted);
    for (int level = 0; level < 3; level++)
        while (!q_empty(&mlfq_q[level])) q_push(&boosted, q_pop(&mlfq_q[level]));
    mlfq_q[0] = boosted;
    for (int i = 0; i < nprocs; i++) {
        procs[i].level = 0;
        procs[i].quantum_used = 0;
        mlfq_expired[procs[i].pid] = false;
    }
    /* A boost starts a fresh round: queued jobs precede the running job. */
    if (r && !q_empty(&mlfq_q[0])) mlfq_expired[r->pid] = true;
    trace("MLFQ global boost");
}

static scheduler_t *all[] = {
    &sched_fcfs, &sched_rr, &sched_sjf, &sched_srtf, &sched_prio, &sched_mlfq
};

void sched_select(const char *name)
{
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (strcmp(all[i]->name, name) == 0) {
            sched = all[i];
            sched->init();
            return;
        }
    }
    die("unknown scheduler '%s' (fcfs, rr, sjf, srtf, prio, mlfq)", name);
}
