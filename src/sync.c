/*
 * sync.c: semaphores, resources and deadlock detection.
 */
#include <string.h>
#include "sync.h"
#include "kernel.h"

ksem_t     sems[MAX_SEMS];
int        nsems = 0;
resource_t resources[MAX_RES];
int        nres = 0;

ksem_t *sem_find(const char *name)
{
    for (int i = 0; i < nsems; i++) if (strcmp(sems[i].name, name) == 0) return &sems[i];
    return NULL;
}

ksem_t *sem_create(const char *name, int init)
{
    if (sem_find(name)) die("semaphore '%s' defined twice", name);
    if (nsems >= MAX_SEMS) die("too many semaphores");
    ksem_t *s = &sems[nsems++];
    strncpy(s->name, name, MAX_NAME - 1);
    s->value = init;
    q_init(&s->waiters);
    return s;
}

resource_t *res_find(const char *name)
{
    for (int i = 0; i < nres; i++) if (strcmp(resources[i].name, name) == 0) return &resources[i];
    return NULL;
}

resource_t *res_create(const char *name, int total)
{
    if (res_find(name)) die("resource '%s' defined twice", name);
    if (nres >= MAX_RES) die("too many resources");
    resource_t *r = &resources[nres++];
    memset(r, 0, sizeof(*r));
    strncpy(r->name, name, MAX_NAME - 1);
    r->total = r->available = total;
    q_init(&r->waiters);
    return r;
}

/* wait(S): if S > 0, take one and go on. Otherwise block in S's list. */
bool sync_wait(pcb_t *p, ksem_t *s)
{
    if (s->value > 0) {
        s->value--;
        trace("P%d wait(%s) -> %d", p->pid, s->name, s->value);
        return true;
    }
    trace("P%d wait(%s) blocks", p->pid, s->name);
    q_push(&s->waiters, p);
    proc_set_state(p, P_WAITING, W_SEM);
    return false;
}

/* signal(S): wake the first waiter, or S++ if nobody waits. */
void sync_signal(pcb_t *p, ksem_t *s)
{
    pcb_t *w = q_pop(&s->waiters);
    if (w) {
        trace("P%d signal(%s) wakes P%d", p->pid, s->name, w->pid);
        kernel_advance(w);                /* w goes past its `wait` op */
    } else {
        s->value++;
        trace("P%d signal(%s) -> %d", p->pid, s->name, s->value);
    }
}

bool res_acquire(pcb_t *p, resource_t *r, int n)
{
    if (n > r->total) die("P%d requests %d of '%s' but only %d exist", p->pid, n, r->name, r->total);
    if (r->available >= n && q_empty(&r->waiters)) {   /* no overtaking the waiters */
        r->available -= n;
        r->allocated[p->pid] += n;
        trace("P%d acquire(%s,%d) -> available %d", p->pid, r->name, n, r->available);
        return true;
    }
    r->requested[p->pid] = n;
    q_push(&r->waiters, p);
    proc_set_state(p, P_WAITING, W_RES);
    trace("P%d acquire(%s,%d) blocks (available %d)", p->pid, r->name, n, r->available);
    return false;
}

void res_release(pcb_t *p, resource_t *r, int n)
{
    if (r->allocated[p->pid] < n)
        die("P%d releases %d of '%s' but holds %d", p->pid, n, r->name, r->allocated[p->pid]);
    r->allocated[p->pid] -= n;
    r->available += n;
    trace("P%d release(%s,%d) -> available %d", p->pid, r->name, n, r->available);

    /* Give the instances to the waiters in FIFO order while they fit. */
    while (!q_empty(&r->waiters)) {
        pcb_t *w = q_peek(&r->waiters);
        int need = r->requested[w->pid];
        if (need > r->available) break;
        q_pop(&r->waiters);
        r->available -= need;
        r->allocated[w->pid] += need;
        r->requested[w->pid] = 0;
        trace("P%d granted %d of '%s'", w->pid, need, r->name);
        kernel_advance(w);
    }
}

/* Textbook multi-instance detection: Work starts at Available. A process
 * whose outstanding Request fits can eventually release its Allocation.
 * Processes holding no instances cannot be members of a resource deadlock.
 * This is a resource detector: semaphores have no ownership relation and
 * arbitrary future signal operations cannot be inferred by this algorithm. */
long deadlock_recoveries = 0, recovery_lost_cpu = 0;
static unsigned long long last_deadlock;

static unsigned long long deadlocked_set(void)
{
    int work[MAX_RES];
    bool finish[MAX_PROCS] = { false };
    for (int j = 0; j < nres; j++) work[j] = resources[j].available;
    for (int i = 0; i < nprocs; i++) {
        bool holds = false;
        for (int j = 0; j < nres; j++)
            if (resources[j].allocated[procs[i].pid] > 0) holds = true;
        finish[i] = !holds;
    }
    bool progress;
    do {
        progress = false;
        for (int i = 0; i < nprocs; i++) {
            if (finish[i]) continue;
            int pid = procs[i].pid;
            bool fits = true;
            for (int j = 0; j < nres; j++)
                if (resources[j].requested[pid] > work[j]) fits = false;
            if (!fits) continue;
            for (int j = 0; j < nres; j++) work[j] += resources[j].allocated[pid];
            finish[i] = true;
            progress = true;
        }
    } while (progress);
    unsigned long long set = 0;
    for (int i = 0; i < nprocs; i++)
        if (!finish[i]) set |= 1ULL << (procs[i].pid - 1);
    return set;
}

void deadlock_check(void)
{
    for (;;) {
        unsigned long long set = deadlocked_set();
        if (!set) { last_deadlock = 0; return; }
        if (set != last_deadlock) {
            printf("DEADLOCK t=%ld pids:", now);
            for (int pid = 1; pid <= nprocs; pid++)
                if (set & (1ULL << (pid - 1))) printf(" %d", pid);
            printf("\n");
        }
        last_deadlock = set;
        if (!cfg.deadlock_recovery || !strcmp(cfg.deadlock_recovery, "none")) return;
        pcb_t *victim = NULL;
        for (int i = 0; i < nprocs; i++) {
            pcb_t *p = &procs[i];
            if (!(set & (1ULL << (p->pid - 1))) || p->state != P_WAITING ||
                p->wait_reason != W_RES) continue;
            if (!victim || (!strcmp(cfg.deadlock_recovery, "least-cpu") &&
                p->cpu_time < victim->cpu_time) ||
                ((!strcmp(cfg.deadlock_recovery, "highest-pid") ||
                  p->cpu_time == victim->cpu_time) && p->pid > victim->pid)) victim = p;
        }
        if (!victim) return;
        printf("RECOVERY t=%ld policy=%s victim=%d lost_cpu=%ld\n", now,
               cfg.deadlock_recovery, victim->pid, victim->cpu_time);
        recovery_lost_cpu += victim->cpu_time;
        deadlock_recoveries++;
        kernel_abort(victim);
        /* Re-evaluate: one abort need not break several independent cycles. */
    }
}
