/* hakios: waiting times and idle outcomes of the scheduler, for board/bench.c (boot-arg cpurq) */
#pragma once
#include <kern/sched.h>
#include <machine/machine_routines.h>
struct hakios_lat { uint64_t n, sum, most, late; };
_Static_assert(TH_BUCKET_SCHED_MAX == 6, "board/bench.c counts six");
extern struct hakios_lat hakios_lats[MAX_CPUS][TH_BUCKET_SCHED_MAX];
extern uint64_t hakios_lat_late;
/* the longest wait since it was last told, each core its own: who, at what priority, bound to a core or a set, and
 * where the thread was runnable from (its state's history says the rest) */
struct hakios_lat_who { uint64_t us, tid, since, same; int pid, pri, base, bucket, bound, flags; char name[24], task[20]; };
extern struct hakios_lat_who hakios_lat_whos[MAX_CPUS];
extern bool hakios_lat_on;
/* a core without work: 0 took back its own, 1 asked for a running one and idled, 2 stole, 3 nothing, 4 as 1 but stole */
extern uint64_t hakios_idle_out[MAX_CPUS][5];
