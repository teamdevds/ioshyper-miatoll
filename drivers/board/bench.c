/*
 * Measurements, for any board: how fast the cores get at memory and how busy each core is. Each has
 * its boot argument, described where it is read. Nothing here touches a device.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>  /* xnu-12377: the KMA flags and kmem_alloc moved to the internal header */

#include "log.h"

extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);

/* (the loader's log as well: the kernel's own log of a run keeps only its end) */
#define tell hakios_say

/*
 * Boot-arg membench=1: how fast this processor reads, writes and copies memory, in MB a second
 * (32 MB at a time, far more than any cache): what the memory's clock allows a processor, which
 * nobody here asks to be raised.
 */
static void
memory_bench(void)
{
	const vm_size_t size = 32u << 20;
	vm_offset_t a = 0, b = 0;
	uint64_t began, ns[3] = { 0, 0, 0 };
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		if (a != 0) {
			kmem_free(kernel_map, a, size);         /* (the first was had, the second not) */
		}
		printf("membench: no memory\n");
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	for (int round = 0; round < 4; round++) {
		uint64_t t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[2] += t;
	}
	tell("membench: on core %llu: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n",
	    (__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff, 4ull * (size >> 20) * 1000000000ull / ns[0],
	    4ull * (size >> 20) * 1000000000ull / ns[1], 4ull * (size >> 20) * 1000000000ull / ns[2]);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

/*
 * Boot-arg membench=2: the same on every core of ours at once (a thread each, started together, 16 MB
 * at a time), 2 s after this starts, so that all the cores are up: the sum of what they get is what
 * the memory gives at the clock it has been left at.
 */
#define BENCH_THREADS   8
static struct {
	volatile uint32_t ready, go, done;
	uint64_t ns[BENCH_THREADS][3];
	uint32_t core[BENCH_THREADS];
} bench;

static void
bench_thread(void *arg, wait_result_t wr __unused)
{
	const vm_size_t size = 16u << 20;
	uintptr_t index = (uintptr_t)arg;
	vm_offset_t a = 0, b = 0;
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		if (a != 0) {
			kmem_free(kernel_map, a, size);
		}
		os_atomic_inc(&bench.ready, relaxed);
		os_atomic_inc(&bench.done, relaxed);
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	os_atomic_inc(&bench.ready, relaxed);
	while (!os_atomic_load(&bench.go, acquire)) {
	}
	bench.core[index] = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	for (int round = 0; round < 4; round++) {
		uint64_t began, t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][2] += t;
	}
	os_atomic_inc(&bench.done, release);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

static void
bench_all(void *arg __unused, wait_result_t wr __unused)
{
	const uint32_t threads = MIN(ml_get_topology_info()->num_cpus, BENCH_THREADS);
	const uint64_t mb = 4 * 16;                     /* per thread and test */
	uint64_t total[3] = { 0, 0, 0 };

	delay_for_interval(2000, NSEC_PER_MSEC);
	for (uintptr_t i = 0; i < threads; i++) {
		thread_t thread;

		if (kernel_thread_start(bench_thread, (void *)i, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			os_atomic_inc(&bench.ready, relaxed);
			os_atomic_inc(&bench.done, relaxed);
		}
	}
	while (os_atomic_load(&bench.ready, relaxed) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	os_atomic_store(&bench.go, 1, release);
	while (os_atomic_load(&bench.done, acquire) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (uint32_t i = 0; i < threads; i++) {
		tell("membench: all at once: core %u: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", bench.core[i],
		    bench.ns[i][0] ? mb * 1000000000ull / bench.ns[i][0] : 0, bench.ns[i][1] ? mb * 1000000000ull / bench.ns[i][1] : 0,
		    bench.ns[i][2] ? mb * 1000000000ull / bench.ns[i][2] : 0);
		for (int k = 0; k < 3; k++) {
			total[k] += bench.ns[i][k] ? mb * 1000000000ull / bench.ns[i][k] : 0;
		}
	}
	tell("membench: all %u at once, together: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", threads, total[0],
	    total[1], total[2]);
}

/*
 * Boot-arg cpuload=MS: every MS milliseconds, how busy each of our cores was meanwhile, in
 * percent, to the loader's log (tools/frames.py shows it per gesture):
 *   tl: u at US 7:NN 6:NN ... 1:NN      the core's number (as in its MPIDR), then its share
 * of the time it was not idle (interrupts included).
 */
static uint32_t load_every_ms;

/*
 * (and with it, a second line: where each core's time went over the same span, from the scheduler's own accounting
 *   tl: u2 at US C:K/U/I/N ...    K kernel %, U user %, I interrupt handlers %, N times the core went idle
 * The big cores read 100 % busy in every tl: u of run 142317, idle home screen included, while the processes' own
 * times (ps) added up to a quarter of one core: busy with what.)
 */
extern bool ml_cpu_time_split(int cpu_id, uint64_t *kernel, uint64_t *user, uint64_t *irq, uint64_t *idles);

static void
load_split(const ml_topology_info_t *topology, uint64_t span, uint64_t us)
{
	static uint64_t kernel_before[MAX_CPUS], user_before[MAX_CPUS], irq_before[MAX_CPUS], idles_before[MAX_CPUS];
	char line[256];
	int at = snprintf(line, sizeof(line), "tl: u2 at %llu", us);

	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
		uint64_t kernel = 0, user = 0, irq = 0, idles = 0;

		if (!ml_cpu_time_split((int)i, &kernel, &user, &irq, &idles)) {
			continue;
		}
		if (at < (int)sizeof(line) - 24 && span != 0) {
			at += snprintf(line + at, sizeof(line) - at, " %u:%llu/%llu/%llu/%llu", (topology->cpus[i].phys_id >> 8) & 0xff,
			    100 * (kernel - kernel_before[i]) / span, 100 * (user - user_before[i]) / span,
			    100 * (irq - irq_before[i]) / span, idles - idles_before[i]);
		}
		kernel_before[i] = kernel;
		user_before[i] = user;
		irq_before[i] = irq;
		idles_before[i] = idles;
	}
	hakios_tl("%s\n", line);
}

/*
 * Boot-arg cpuwho=MS (with cpuload): every MS milliseconds, which thread is on each big core (the two of the top
 * cluster), counted; once a second the most seen per core, to the loader's log:
 *   tl: who at US C: PID/TID/NAME/PRI*N ...    N samples of that thread, idle for the core's idle thread
 * (the big cores never went idle in run 143246: kernel 45-73 % and user 26-55 % of their time, with whom.)
 */
extern bool ml_cpu_current(int cpu_id, uint64_t *tid, int *pid, char *name, int *pri, bool *idle, bool *state_idle,
    uint64_t *pc, bool *user);
static uint32_t who_every_ms;

#define WHO_SLOTS 24
struct who_slot {
	uint64_t tid;
	int pid, pri;
	uint32_t seen, state_idle, user;
	bool idle;
	char name[32];
};
/* the kernel PCs seen on each big core when the scheduler did not have it idle */
#define WHO_PCS 32
static struct {
	uint64_t pc;
	uint32_t seen;
} who_pcs[2][WHO_PCS];

static void
who_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	static struct who_slot slots[2][WHO_SLOTS];
	unsigned int cpus[2] = { MAX_CPUS, MAX_CPUS };
	unsigned int big = 0;
	uint64_t next = 0;

	/* the A76s: MPIDR 6 and 7 */
	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && big < 2; i++) {
		if (((topology->cpus[i].phys_id >> 8) & 0xff) >= 6) {
			cpus[big++] = i;
		}
	}
	for (;;) {
		uint64_t now, us;

		delay_for_interval(who_every_ms, NSEC_PER_MSEC);
		for (unsigned int c = 0; c < big; c++) {
			char name[64] = { 0 };
			uint64_t tid = 0;
			int pid = -1, pri = 0;
			bool idle = false, state_idle = false, user = false;
			uint64_t pc = 0;
			unsigned int k;

			if (!ml_cpu_current((int)cpus[c], &tid, &pid, name, &pri, &idle, &state_idle, &pc, &user)) {
				continue;
			}
			if (!state_idle && !user && pc != 0) {
				for (k = 0; k < WHO_PCS && who_pcs[c][k].seen != 0 && who_pcs[c][k].pc != pc; k++) {
				}
				if (k < WHO_PCS) {
					who_pcs[c][k].pc = pc;
					who_pcs[c][k].seen++;
				}
			}
			for (k = 0; k < WHO_SLOTS && slots[c][k].seen != 0 && slots[c][k].tid != tid; k++) {
			}
			if (k == WHO_SLOTS) {
				k = WHO_SLOTS - 1;      /* (full: the last slot takes all the rest) */
			}
			if (slots[c][k].seen == 0) {
				slots[c][k].tid = tid;
				slots[c][k].pid = pid;
				slots[c][k].idle = idle;
				strlcpy(slots[c][k].name, name, sizeof(slots[c][k].name));
			}
			slots[c][k].pri = pri;
			slots[c][k].seen++;
			slots[c][k].state_idle += state_idle;
			slots[c][k].user += user;
		}
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		if (us < next) {
			continue;
		}
		next = us + NSEC_PER_SEC;
		for (unsigned int c = 0; c < big; c++) {
			char line[320];
			int at = snprintf(line, sizeof(line), "tl: who at %llu %u:", us / 1000, (topology->cpus[cpus[c]].phys_id >> 8) & 0xff);

			for (unsigned int shown = 0; shown < 6; shown++) {
				unsigned int best = WHO_SLOTS;

				for (unsigned int k = 0; k < WHO_SLOTS; k++) {
					if (slots[c][k].seen != 0 && (best == WHO_SLOTS || slots[c][k].seen > slots[c][best].seen)) {
						best = k;
					}
				}
				if (best == WHO_SLOTS) {
					break;
				}
				if (at < (int)sizeof(line) - 48) {
					at += snprintf(line + at, sizeof(line) - at, " %d/%llu/%s/%d*%u(i%u,u%u)", slots[c][best].pid,
					    slots[c][best].tid, slots[c][best].idle ? "idle" : (slots[c][best].name[0] ? slots[c][best].name : "-"),
					    slots[c][best].pri, slots[c][best].seen, slots[c][best].state_idle, slots[c][best].user);
				}
				slots[c][best].seen = 0;
			}
			bzero(slots[c], sizeof(slots[c]));
			hakios_tl("%s\n", line);
			at = snprintf(line, sizeof(line), "tl: whopc at %llu %u:", us / 1000, (topology->cpus[cpus[c]].phys_id >> 8) & 0xff);
			for (unsigned int shown = 0; shown < 8; shown++) {
				unsigned int best = WHO_PCS;

				for (unsigned int k = 0; k < WHO_PCS; k++) {
					if (who_pcs[c][k].seen != 0 && (best == WHO_PCS || who_pcs[c][k].seen > who_pcs[c][best].seen)) {
						best = k;
					}
				}
				if (best == WHO_PCS) {
					break;
				}
				if (at < (int)sizeof(line) - 32) {
					at += snprintf(line + at, sizeof(line) - at, " %llx*%u", who_pcs[c][best].pc, who_pcs[c][best].seen);
				}
				who_pcs[c][best].seen = 0;
			}
			bzero(who_pcs[c], sizeof(who_pcs[c]));
			hakios_tl("%s\n", line);
		}
	}
}

/*
 * Boot-arg cpurq=MS (with cpuload): every MS milliseconds the scheduler's queues, read without a lock; once a second:
 *   tl: rq at US sets C:S... | waiting W% (idle small I%) avg A max M | per core C:Q...
 * C:S each core's processor set; W the share of looks with any thread queued (not running) anywhere, I of those with a
 * small core (MPIDR < 6) idle and recommended at the same time; A the queued threads on average (tenths), M the most;
 * C:Q the queued threads each core saw, summed. Whether the small cores could take work the big ones queue (run 151806:
 * the small cores 1-3 went idle 33 times in 3 minutes and ran nothing).
 */
extern bool ml_cpu_sched(int cpu_id, uint32_t *pset, int *runq, int *rt, bool *is_idle, bool *recommended);
static uint32_t rq_every_ms;

/*
 * With cpurq, every 3 s:
 *   tl: lat at US Q:N/A/L/M/B ... | idle C:t/r/s/n/k ...
 * Q the QoS bucket (0 fixed, 1 foreground, 2 initiated, 3 default, 4 utility, 5 background), N the times one of its
 * threads got a core, A the average wait for it in us, L those over 16 ms, M the longest in ms, B the N on the big
 * cores in percent; then for each core, what it did without work of its own (kern/hakios_lat.h).
 */
/* (as in osfmk/kern/hakios_lat.h, which this side does not see) */
#define LAT_BUCKETS 6
struct hakios_lat { uint64_t n, sum, most, late; };
extern struct hakios_lat hakios_lats[MAX_CPUS][LAT_BUCKETS];
extern uint64_t hakios_lat_late;
extern bool hakios_lat_on;
extern uint64_t hakios_idle_out[MAX_CPUS][5];
struct hakios_lat_who { uint64_t us, tid, since, same; int pid, pri, base, bucket, bound, flags; char name[24], task[20]; };
extern struct hakios_lat_who hakios_lat_whos[MAX_CPUS];

static void
lat_say(uint64_t us)
{
	static struct hakios_lat was[MAX_CPUS][LAT_BUCKETS];
	static uint64_t out_was[MAX_CPUS][5];
	const ml_topology_info_t *topology = ml_get_topology_info();
	char line[480];
	int at = snprintf(line, sizeof(line), "tl: lat at %llu", us);

	for (uint32_t b = 0; b < LAT_BUCKETS; b++) {
		uint64_t n = 0, sum = 0, late = 0, most = 0, big = 0, a = 0, m = 0;

		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			struct hakios_lat *l = &hakios_lats[i][b], *w = &was[i][b], now = *l;

			n += now.n - w->n;
			sum += now.sum - w->sum;
			late += now.late - w->late;
			most = MAX(most, now.most);
			if (((topology->cpus[i].phys_id >> 8) & 0xff) >= 6) {
				big += now.n - w->n;
			}
			l->most = 0;
			*w = now;
		}
		if (n == 0) {
			continue;
		}
		absolutetime_to_nanoseconds(sum / n, &a);
		absolutetime_to_nanoseconds(most, &m);
		at += snprintf(line + at, sizeof(line) - at, " %u:%llu/%llu/%llu/%llu/%llu", b, n, a / 1000, late, m / 1000000, 100 * big / n);
	}
	/* tl: long MS pid P(NAME) tid T pri P/BASE bucket B bound C flags F since US: the waits of a second and more */
	for (unsigned int i = 0; i < MAX_CPUS; i++) {
		struct hakios_lat_who w = hakios_lat_whos[i];
		uint64_t ns = 0, since = 0, same = 0;
		char name[32] = "";

		if (w.us == 0) {
			continue;
		}
		hakios_lat_whos[i].us = 0;
		absolutetime_to_nanoseconds(w.us, &ns);
		absolutetime_to_nanoseconds(w.since, &since);
		absolutetime_to_nanoseconds(w.same, &same);
		if (w.pid > 0) {
			proc_name(w.pid, name, sizeof(name));
		}
		hakios_tl("tl: long %llu pid %d(%s) tid %llu pri %d/%d bucket %d bound %d flags %x since %llu on %u same %llu\n", ns / 1000000,
		    w.pid, name, w.tid, w.pri, w.base, w.bucket, w.bound, w.flags, since / 1000, i, same / 1000000);
	}
	at += snprintf(line + at, sizeof(line) - at, " | idle");
	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && at < (int)sizeof(line) - 60; i++) {
		at += snprintf(line + at, sizeof(line) - at, " %u", (topology->cpus[i].phys_id >> 8) & 0xff);
		for (int k = 0; k < 5; k++) {
			uint64_t v = hakios_idle_out[i][k];

			at += snprintf(line + at, sizeof(line) - at, "%c%llu", k ? '/' : ':', v - out_was[i][k]);
			out_was[i][k] = v;
		}
	}
	hakios_tl("%s\n", line);
}

static void
rq_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t next = 0, looks = 0, waiting = 0, idle_small = 0, queued = 0, most = 0;
	uint64_t per[MAX_CPUS] = { 0 };
	uint32_t sets[MAX_CPUS] = { 0 };

	for (;;) {
		uint64_t now, us;
		int total = 0;
		bool small_free = false;
		uint32_t seen_sets[MAX_CPUS];
		unsigned int nsets = 0;

		delay_for_interval(rq_every_ms, NSEC_PER_MSEC);
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint32_t pset = 0;
			int runq = 0, rt = 0;
			bool idle = false, rec = false;
			unsigned int k;

			if (!ml_cpu_sched((int)topology->cpus[i].cpu_id, &pset, &runq, &rt, &idle, &rec)) {
				continue;
			}
			sets[i] = pset;
			per[i] += (uint64_t)runq;
			for (k = 0; k < nsets && seen_sets[k] != pset; k++) {
			}
			if (k == nsets) {
				/* (a set's queue is counted once, by the first core of it, with its real-time queue) */
				seen_sets[nsets++] = pset;
				total += runq + rt;
			}
			if (((topology->cpus[i].phys_id >> 8) & 0xff) < 6 && idle && rec) {
				small_free = true;
			}
		}
		looks++;
		if (total > 0) {
			waiting++;
			idle_small += small_free;
		}
		queued += (uint64_t)total;
		most = MAX(most, (uint64_t)total);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		if (us < next) {
			continue;
		}
		next = us + NSEC_PER_SEC;
		if (!hakios_lat_on) {
			nanoseconds_to_absolutetime(16 * NSEC_PER_MSEC, &hakios_lat_late);
			hakios_lat_on = true;
		} else {
			static uint32_t third;

			if (++third % 3 == 0) {
				lat_say(us / 1000);
			}
		}
		{
			char line[320];
			int at = snprintf(line, sizeof(line), "tl: rq at %llu sets", us / 1000);

			for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%u", (topology->cpus[i].phys_id >> 8) & 0xff, sets[i]);
			}
			at += snprintf(line + at, sizeof(line) - at, " | waiting %llu%% (idle small %llu%%) avg %llu max %llu | per core",
			    looks ? 100 * waiting / looks : 0, looks ? 100 * idle_small / looks : 0, looks ? 10 * queued / looks : 0, most);
			for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && at < (int)sizeof(line) - 16; i++) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%llu", (topology->cpus[i].phys_id >> 8) & 0xff, per[i]);
			}
			hakios_tl("%s\n", line);
		}
		looks = waiting = idle_small = queued = most = 0;
		bzero(per, sizeof(per));
	}
}

static void
load_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();

	for (;;) {
		char line[192];
		int at;
		uint64_t now, us;

		delay_for_interval(load_every_ms, NSEC_PER_MSEC);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		at = snprintf(line, sizeof(line), "tl: u at %llu", us / 1000);
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			if (at < (int)sizeof(line) - 12) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%llu", (topology->cpus[i].phys_id >> 8) & 0xff,
				    100 * busy / (now - then));
			}
		}
		load_split(topology, now - then, us / 1000);
		then = now;
		hakios_tl("%s\n", line);
	}
}

/*
 * Boot-arg touch_synth=S (S seconds after the cores' clocks are set; 0 or absent: off): a finger that is not there, for
 * measurements that need gestures without a person at the phone (tools/frames.py, tools/latency.py with touch_lat=1).
 * Posted as the touch driver posts them (hakios_touch_post, finger 9, pixels of a 1080 x 2400 screen, a sample every
 * 8 ms as a 120 Hz touch chip): once a swipe up from the bottom edge (the lock screen away), then for ever: three swipes
 * left and three right between home pages, a tap at the first icon, the home swipe up from the bottom edge. Each
 * gesture says "tl: synth WHAT at US" first. touch_synth_x/touch_synth_y: the tap's point (default 165, 420).
 */
#define SYNTH_FINGER    9
#define SYNTH_SAMPLE_MS 8
/* pixels to the touch queue's 0..65535, as ft8756.c scales the chip's reports */
#define SYNTH_X(px)     ((uint32_t)(px) * 65535u / 1079u)
#define SYNTH_Y(px)     ((uint32_t)(px) * 65535u / 2399u)

static uint32_t synth_tap_x = 165, synth_tap_y = 420;

static void
synth_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static void
synth_say(const char *what)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	hakios_tl("tl: synth %s at %llu\n", what, ns / 1000);
}

/*
 * Boot-arg touch_synth_rest=N: the finger rests N ms where it touched before a swipe moves (default 0: it moves 8 ms after
 * it came down). A real finger rests a little before it moves, so UIKit's work for the touch's beginning (hit test, the
 * gesture recognizers' setup: 15-28 ms of SpringBoard's main thread, runs 224253/225850) lands before the content moves
 * rather than on its first frame.
 */
static uint32_t synth_rest_ms;

/*
 * Boot-arg touch_synth_rounds=N: the gestures stop after N rounds (default 0: for ever), the phone left on its home
 * screen (each round ends with the home swipe) -- for what the home screen costs while nobody touches it.
 */
static uint32_t synth_rounds;

static void
synth_swipe(const char *what, int x0, int y0, int x1, int y1, uint32_t ms)
{
	uint32_t steps = ms / SYNTH_SAMPLE_MS;

	synth_say(what);
	hakios_touch_post(HAKIOS_TOUCH_DOWN, SYNTH_FINGER, SYNTH_X(x0), SYNTH_Y(y0));
	if (synth_rest_ms != 0) {
		synth_ms(synth_rest_ms);
		synth_say("moves");
	}
	for (uint32_t i = 1; i <= steps; i++) {
		synth_ms(SYNTH_SAMPLE_MS);
		hakios_touch_post(HAKIOS_TOUCH_MOVE, SYNTH_FINGER, SYNTH_X(x0 + (x1 - x0) * (int)i / (int)steps),
		    SYNTH_Y(y0 + (y1 - y0) * (int)i / (int)steps));
	}
	synth_ms(SYNTH_SAMPLE_MS);
	hakios_touch_post(HAKIOS_TOUCH_UP, SYNTH_FINGER, SYNTH_X(x1), SYNTH_Y(y1));
}

static void
synth_tap(const char *what, uint32_t x, uint32_t y)
{
	synth_say(what);
	hakios_touch_post(HAKIOS_TOUCH_DOWN, SYNTH_FINGER, SYNTH_X(x), SYNTH_Y(y));
	synth_ms(64);
	hakios_touch_post(HAKIOS_TOUCH_UP, SYNTH_FINGER, SYNTH_X(x), SYNTH_Y(y));
}

/*
 * Boot-arg touch_synth_suite=1: instead of the home-page round, a round across the system (pixels of the 1080 x 2400
 * panel; the icons where the stock first home page has them -- Settings 4th row 1st column, Calendar 1st row 2nd):
 * open Settings, a fling down its list and one back up, home; open Calendar, a fling up and one down, home; Control
 * Center pulled down from the top right corner and put away with a swipe up from the bottom edge; a page swipe each way.
 * Each gesture says "tl: synth WHAT at US" first (tools/anim.py: the frames each one makes, until the screen is still).
 */
static uint32_t synth_suite;

static void
synth_suite_round(void)
{
	synth_tap("open-settings", 170, 1647);
	synth_ms(3000);
	synth_swipe("settings-fling-down", 540, 1900, 540, 700, 160);
	synth_ms(2500);
	synth_swipe("settings-fling-up", 540, 700, 540, 1900, 160);
	synth_ms(2500);
	synth_swipe("home-from-settings", 540, 2390, 540, 1300, 160);
	synth_ms(3000);
	synth_tap("open-calendar", 415, 824);
	synth_ms(3000);
	synth_swipe("calendar-fling-up", 540, 1900, 540, 700, 160);
	synth_ms(2500);
	synth_swipe("calendar-fling-down", 540, 700, 540, 1900, 160);
	synth_ms(2500);
	synth_swipe("home-from-calendar", 540, 2390, 540, 1300, 160);
	synth_ms(3000);
	synth_swipe("cc-open", 1000, 4, 1000, 1300, 200);
	synth_ms(2500);
	synth_swipe("cc-close", 540, 2390, 540, 1300, 160);
	synth_ms(2500);
	synth_swipe("page-left", 900, 1300, 180, 1300, 240);
	synth_ms(2000);
	synth_swipe("page-right", 180, 1300, 900, 1300, 240);
	synth_ms(2500);
}

static void
synth_thread(void *arg, wait_result_t wr __unused)
{
	uint32_t after_s = (uint32_t)(uintptr_t)arg;

	synth_ms(after_s * 1000);
	tell("bench: touch_synth: the gestures start (tap at %u, %u)\n", synth_tap_x, synth_tap_y);
	synth_swipe("unlock", 540, 2390, 540, 1100, 240);
	synth_ms(3000);
	for (uint32_t round = 1; synth_suite; round++) {
		synth_suite_round();
		if (synth_rounds != 0 && round >= synth_rounds) {
			synth_say("done");
			return;
		}
	}
	for (uint32_t round = 1;; round++) {
		for (int i = 0; i < 3; i++) {
			synth_swipe("page-left", 900, 1300, 180, 1300, 240);
			synth_ms(1500);
		}
		for (int i = 0; i < 3; i++) {
			synth_swipe("page-right", 180, 1300, 900, 1300, 240);
			synth_ms(1500);
		}
		synth_tap("tap-icon", synth_tap_x, synth_tap_y);
		synth_ms(3000);
		synth_swipe("home", 540, 2390, 540, 1300, 160);
		synth_ms(3000);
		if (synth_rounds != 0 && round >= synth_rounds) {
			synth_say("done");
			return;
		}
	}
}

void hakios_cputop_start(void);

static void
hakios_touch_synth_start(void)
{
	uint32_t after_s = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touch_synth", &after_s, sizeof(after_s)) || after_s == 0) {
		return;
	}
	PE_parse_boot_argn("touch_synth_x", &synth_tap_x, sizeof(synth_tap_x));
	PE_parse_boot_argn("touch_synth_y", &synth_tap_y, sizeof(synth_tap_y));
	PE_parse_boot_argn("touch_synth_rest", &synth_rest_ms, sizeof(synth_rest_ms));
	PE_parse_boot_argn("touch_synth_rounds", &synth_rounds, sizeof(synth_rounds));
	PE_parse_boot_argn("touch_synth_suite", &synth_suite, sizeof(synth_suite));
	if (kernel_thread_start(synth_thread, (void *)(uintptr_t)after_s, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Boot-arg hakios_edges (default 1; 0: as before): the scheduler may move threads between the big and the small cluster
 * and the idle cluster may steal from the busy one (machine_routines.c: ml_hakios_edges). Weights in us:
 * hakios_edge_out (default 0, leaving the boot processor's cluster -- the A76s) and hakios_edge_back (default 0).
 * Once both clusters are up; says so in the log ("tl: edges").
 */
extern bool ml_hakios_edges(uint32_t out_us, uint32_t back_us, uint32_t *num_out);

static void
edges_thread(void *arg __unused, wait_result_t wr __unused)
{
	uint32_t out_us = 64, back_us = 0, opened = 0;

	PE_parse_boot_argn("hakios_edge_out", &out_us, sizeof(out_us));
	PE_parse_boot_argn("hakios_edge_back", &back_us, sizeof(back_us));
	for (int tries = 0; tries < 600; tries++) {
		if (ml_hakios_edges(out_us, back_us, &opened)) {
			hakios_tl("tl: edges opened: %u (weights out %u us, back %u us) after %d tries, %u cores, foreign %x %x\n",
			    opened & 0xff, out_us, back_us, tries, opened >> 8 & 0xff, opened >> 16 & 0xff, opened >> 24);
			return;
		}
		delay_for_interval(100, NSEC_PER_MSEC);
	}
	hakios_tl("tl: edges: still one cluster after 60 s, nothing changed\n");
}

/*
 * Boot-arg apfs_stats_ms=N: every N ms the root volume's counters (tl: fs, apfs_vfsops.c apfs_stats_brief) and the
 * storage requests (tl: ufs requests bytes wait_us), cumulative: where page-ins spend their time.
 */
extern void apfs_stats_brief(void);
extern void hakios_ufs_counts(uint64_t *requests, uint64_t *bytes, uint64_t *wait_us);
static uint32_t fs_every_ms;
extern unsigned int vm_page_free_count, vm_page_speculative_count, vm_page_inactive_count, vm_page_active_count,
    vm_page_wire_count, vm_page_internal_count, vm_page_external_count;
extern uint32_t c_segment_pages_compressed;
extern uint64_t max_mem;

static void
fs_thread(void *arg __unused, wait_result_t wr __unused)
{
	for (;;) {
		uint64_t r, b, w, ns;

		delay_for_interval(fs_every_ms, NSEC_PER_MSEC);
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_ufs_counts(&r, &b, &w);
		hakios_tl("tl: ufs %llu %llu %llu at %llu free %u spec %u inactive %u active %u wired %u internal %u external %u compressed %llu total %llu MB\n", r, b, w, ns / 1000,
		    vm_page_free_count, vm_page_speculative_count, vm_page_inactive_count, vm_page_active_count, vm_page_wire_count,
		    vm_page_internal_count, vm_page_external_count, (unsigned long long)c_segment_pages_compressed,
		    (unsigned long long)(max_mem >> 20));
		apfs_stats_brief();
	}
}

/*
 * Boot-arg memtop=S: every S seconds the 16 processes of the largest footprint (task ledger phys_footprint:
 * resident + compressed, its own) as "tl: mem at US name:MB ...", and the GPU's clients and surfaces
 * (BoardGPU.cpp hakios_gpu_memory_report) as "tl: gm ..." lines.
 */
extern void hakios_memtop_line(char *out, size_t room);   /* (arch/arm64/kernel/prof.c: the task list is Mach's) */
extern int hakios_gpu_memory_report(char *out, size_t room);
static uint32_t memtop_every_s;

static void
memtop_thread(void *arg __unused, wait_result_t wr __unused)
{
	static char text[8192];

	for (;;) {
		char line[700];
		uint64_t ns;
		int at;

		delay_for_interval(memtop_every_s * 1000, NSEC_PER_MSEC);
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		at = snprintf(line, sizeof(line), "tl: mem at %llu", ns / 1000);
		hakios_memtop_line(line + at, sizeof(line) - at);
		hakios_tl("%s\n", line);
		{
			int len = hakios_gpu_memory_report(text, 8192);
			char *l = text;

			for (int i = 0; i < len && text[i] != 0; i++) {
				if (text[i] == '\n') {
					text[i] = 0;
					hakios_tl("tl: gm %s\n", l);
					l = text + i + 1;
				}
			}
		}
	}
}

void
hakios_cpuload_start(void)
{
	thread_t thread;

	if (PE_parse_boot_argn("memtop", &memtop_every_s, sizeof(memtop_every_s)) && memtop_every_s != 0 &&
	    kernel_thread_start(memtop_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}

	if (PE_parse_boot_argn("apfs_stats_ms", &fs_every_ms, sizeof(fs_every_ms)) && fs_every_ms != 0 &&
	    kernel_thread_start(fs_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}

	hakios_touch_synth_start();
	hakios_cputop_start();
	{
		uint32_t edges = 1;      /* (with hakios_esplit, sched_clutch.c: A/B 162531 vs 163428) */

		PE_parse_boot_argn("hakios_edges", &edges, sizeof(edges));
		if (edges != 0 && kernel_thread_start(edges_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}         /* boot-arg cputop=S (cputop.c), never started before */

	if (!PE_parse_boot_argn("cpuload", &load_every_ms, sizeof(load_every_ms)) || load_every_ms == 0) {
		return;
	}
	if (kernel_thread_start(load_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (PE_parse_boot_argn("cpurq", &rq_every_ms, sizeof(rq_every_ms)) && rq_every_ms != 0 &&
	    kernel_thread_start(rq_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (PE_parse_boot_argn("cpuwho", &who_every_ms, sizeof(who_every_ms)) && who_every_ms != 0 &&
	    kernel_thread_start(who_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* (which of the two above, if any) */
void
hakios_membench(void)
{
	uint32_t mode = 0;

	PE_parse_boot_argn("membench", &mode, sizeof(mode));
	if (mode == 1) {
		memory_bench();
	} else if (mode == 2) {
		thread_t thread;

		if (kernel_thread_start(bench_all, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
