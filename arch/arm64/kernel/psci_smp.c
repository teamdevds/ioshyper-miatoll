/*
 * More than one processor on generic (non-Apple) ARMv8 boards.
 *
 * On Apple hardware the other cores are powered up by closed drivers. Here
 * the firmware does it, through the standard power interface of ARM systems
 * (PSCI): CPU_ON starts a core at an address of the caller's choice, CPU_OFF
 * stops the calling core for good. The address we give is the kernel's own
 * reset vector (LowResetVectorBase in start.s), so that a new core takes the
 * path Apple's cores take: it finds its cpu data by its MPIDR, turns the MMU
 * on and comes out in arm_init_cpu(). The calls are made with SMC or, under
 * a hypervisor that implements them itself, with HVC; the boot loader says
 * which (/chosen/psci-method).
 *
 * The platform expert (iokit/Kernel/GenericARMPE.cpp) registers the cores of
 * the device tree and starts them here, one after the other. Signals between
 * processors are interrupts of the GIC (gic_v3_irq.c).
 *
 * A new core begins with its MMU and caches off, and what it reads then it
 * reads from memory. On real hardware that is not the same as what the
 * running processors see: under Qualcomm's hypervisor (the phone this was
 * written for) a line that is dirty in another core's cache is simply not
 * there yet. QEMU has no cache and shows none of this. So before CPU_ON
 * everything that core will read before its MMU is on is written back to
 * memory (psci_smp_start_cpu()), and what it writes in that state is read
 * only after throwing away the reader's cached copy.
 *
 * The other half is the way out. The kernel ends by returning to the boot
 * loader (loader_return.c), and the loader gets back only what it started:
 * one core, the boot processor's. psci_smp_stop_others() makes every other
 * core switch itself off first, wherever it is.
 */
#include <mach/mach_types.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/kalloc.h>
#include <kern/misc_protos.h>
#include <libkern/kernel_mach_header.h>
#include <machine/atomic.h>

#include <kern/processor.h>

/*
 * The boot processor's number. (Not the kernel's master_cpu: nothing sets it in this kernel, it stays -1,
 * and with it the boot processor took itself for another core at the return to the loader.)
 */
static inline int
psci_smp_boot_cpu(void)
{
	return master_processor->cpu_id;
}

/* The same, for those that cannot see processor_t's fields (iokit/Kernel/GenericARMPE.cpp) */
int
psci_smp_boot_cpu_number(void)
{
	return psci_smp_boot_cpu();
}
#include <arm/caches_internal.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/proc_reg.h>
#include <arm64/psci_smp.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>
#include <vm/pmap.h>

#if defined(GENERIC_PSCI_SMP)

#define PSCI_CPU_SUSPEND        0xC4000001u
#define PSCI_FEATURES           0x8400000Au
#define PSCI_CPU_OFF            0x84000002u
#define PSCI_CPU_ON             0xC4000003u
#define PSCI_AFFINITY_INFO      0xC4000004u
#define PSCI_SYSTEM_RESET       0x84000009u
#define PSCI_AFFINITY_OFF       1

#define PSCI_SMP_START_SECONDS  5       /* how long a started core is waited for */
#define PSCI_SMP_STOP_SECONDS   3       /* ... and the cores that were told to stop */

extern void loader_return(void);
extern void loader_log_putc(char c);
extern unsigned long gVirtBase, gPhysBase;

/* The firmware is called with HVC, not SMC. (start.s reads this too, at its physical address.) */
uint32_t psci_smp_hvc;

/*
 * hakios: where the loader wants the other cores started (/chosen/hakios,secondary-entry), 0 if
 * nowhere in particular. Its code puts the pointer-authentication keys in place first -- under
 * Qualcomm's hypervisor the kernel's own writes to those registers do not take -- and goes on to the
 * address given as the CPU_ON context, the kernel's reset vector.
 */
static uint64_t psci_smp_loader_entry;

/*
 * Left by a core that took an exception between its first instruction and the kernel's vectors
 * (Lsecondary_early_exception in start.s). That core writes it with its cache off; it has a
 * cache line to itself so that looking at memory does not disturb anything else.
 */
struct psci_smp_start_fault {
	uint64_t valid, mpidr, esr, elr, far, lr, sp, unused;
} psci_smp_start_fault __attribute__((aligned(64)));
_Static_assert(sizeof(struct psci_smp_start_fault) == 64, "one cache line");

static uint32_t psci_smp_cpu_stage[MAX_CPUS];   /* PSCI_SMP_CPU_*, by cpu number */
static uint32_t psci_smp_started;               /* a bit per core that CPU_ON was granted for */

static int      psci_smp_stop_owner = -1;       /* the processor that began the return to the boot loader */
static bool     psci_smp_boot_wanted;           /* it was not the boot processor: that one is to finish */
static bool     psci_smp_boot_busy;             /* ... and has begun to */
static bool     psci_smp_stopping;              /* every other core switches itself off */

static int64_t
psci_call(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arg1;
	register uint64_t x2 __asm__("x2") = arg2;
	register uint64_t x3 __asm__("x3") = arg3;

	if (psci_smp_hvc) {
		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
                    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	} else {
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
                    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
	return (int64_t)x0;
}

/*
 * (2026-12-14, heat) An idle core here only ever waited in WFI, its power on; HyperOS spends most of its idle time in the
 * cores' retention state instead (its device tree: cpus/idle-states/medium-cluster0-c4 and large-cluster1-c4,
 * arm,psci-suspend-param 0x00000004, exit latency 130 us, minimum residency 560 us, no local-timer-stop; Linux names it
 * "ret": 525 s of it against 254 s of WFI on the owner's phone). Its StateType is standby: the core keeps its context, and
 * CPU_SUSPEND returns as WFI does, at an interrupt -- so this is a WFI the firmware may take deeper, nothing to restore.
 * Taken only when the next timer is DEEP_IDLE_MIN_US away and the core's last wait was that long too: a core woken often
 * (in use) waits in WFI as before, so nothing is slower. The firmware's first refusal turns it off for good.
 * Boot-args: deep_idle=0 (WFI only), deep_idle_state=N (another power_state), deep_idle_us=N.
 */
#define DEEP_IDLE_MIN_US        2000
static uint32_t psci_smp_deep_on = 0, psci_smp_deep_state = 0x00000011, psci_smp_deep_us = DEEP_IDLE_MIN_US;
static uint64_t psci_smp_deep_min;              /* DEEP_IDLE_MIN_US as absolute time; 0: not yet known */
static uint64_t psci_smp_idle_len[MAX_CPUS];    /* each core's last wait */
uint64_t psci_smp_deep_idles[MAX_CPUS];         /* retention waits taken, by cpu number (cputop.c says them) */
int64_t psci_smp_deep_status;                   /* the firmware's first refusal (0: none) */

static int64_t psci_call(uint64_t function, uint64_t arg1, uint64_t arg2, uint64_t arg3);

/*
 * (2026-12-20, miatoll) deep_idle=2: an idle core switched OFF ("pc": SM7125's device tree, lpm-levels pm-cpu-level@1,
 * psci-cpu-mode 3, is-reset, use-broadcast-timer -> power_state 0x40000003, extended format: PSCI_FEATURES says 3). The
 * core loses everything: it comes back through the loader's secondary_cpu_entry (pointer-authentication keys) to
 * LowResetVectorBase, which takes cpu_reset_handler = resume_idle_cpu -> arm_init_idle_cpu() -> psci_smp_idle_resume()
 * (the GIC's CPU interface, CNTKCTL, its virtual timer) -> cpu_idle_exit(TRUE): XNU's own way back from a non-retention
 * idle. Its virtual timer stops with it: the SoC's memory-mapped timer, frame 0 (0x17c21000, SPI 8 -- the one Linux
 * broadcasts with), is set to the earliest deadline of the cores that are off; its interrupt signals those that are due.
 * Interrupts between processors wake a core that is off (its redistributor stays on). The firmware's first refusal
 * turns it off for good. deep_idle_us (default 5000) is the least expected idle for it.
 */
#define PSCI_OFF_STATE          0x40000003u     /* pc */
#define PSCI_RAIL_STATE         0x40000004u     /* rail-pc: the core's rail too (Android: from 4001 / 5555 us) */
#define BC_FRAME_PHYS           0x17c21000ULL
#define BC_INTID                (32 + 8)
#define BC_CNTPCT               0x00
#define BC_CNTP_CVAL            0x20
#define BC_CNTP_CTL             0x2c
static bool psci_off_on;                        /* deep_idle=2 and the broadcast timer is there */
static int bc_cpu = -1;                         /* the core the broadcast interrupt goes to: never switched off */
static uint32_t psci_rail_us = 0;      /* (12-20 trial 3: no gain over pc; off unless asked) */            /* deep_rail_us: the least expected idle for rail-pc, 0: never */
static uint64_t psci_rail_min;
uint64_t psci_smp_rail_idles[MAX_CPUS];
static vm_offset_t bc_frame;
static int64_t bc_offset;                       /* frame count - mach_absolute_time() */
static uint64_t bc_deadline[MAX_CPUS];
static uint32_t bc_mask;                        /* cores that are (going) off */
static hw_lock_data_t bc_lock;
static struct { uint64_t cntkctl, cntv_cval, cntv_ctl, reset_handler; } off_save[MAX_CPUS];
uint64_t psci_smp_off_returns[MAX_CPUS];        /* CPU_SUSPEND came back without the core going off */
uint64_t psci_smp_bc_fires;
extern char resume_idle_cpu[];

static void
bc_program_locked(void)
{
	uint64_t least = UINT64_MAX;

	for (int i = 0; i < MAX_CPUS; i++) {
		if ((bc_mask & (1u << i)) && bc_deadline[i] < least) {
			least = bc_deadline[i];
		}
	}
	if (least == UINT64_MAX) {
		*(volatile uint32_t *)(bc_frame + BC_CNTP_CTL) = 0;
	} else {
		*(volatile uint64_t *)(bc_frame + BC_CNTP_CVAL) = (uint64_t)((int64_t)least + bc_offset);
		*(volatile uint32_t *)(bc_frame + BC_CNTP_CTL) = 1;            /* enabled, not masked */
	}
	__builtin_arm_dsb(DSB_SY);
}

static void
bc_irq(__unused void *context, __unused uint32_t intid)
{
	uint64_t now = mach_absolute_time();
	uint32_t due = 0;

	hw_lock_lock(&bc_lock, LCK_GRP_NULL);
	psci_smp_bc_fires++;
	for (int i = 0; i < MAX_CPUS; i++) {
		if ((bc_mask & (1u << i)) && bc_deadline[i] <= now + 200) {
			due |= 1u << i;
			bc_deadline[i] = UINT64_MAX - 1;        /* (signalled once; it clears itself when it is back) */
		}
	}
	bc_program_locked();
	hw_lock_unlock(&bc_lock);
	for (int i = 0; i < MAX_CPUS; i++) {
		if ((due & (1u << i)) && cpu_datap(i) != NULL) {
			gic_v3_irq_signal(cpu_datap(i)->cpu_phys_id);
		}
	}
}

/* thread context, once, after the GIC is up (the first psci_smp_start_cpu()) */
static void
psci_off_setup(void)
{
	extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid),
	    void *context);
	extern void loader_log_line(const char *line);
	uint32_t want = 0;
	char line[160];
	uint64_t a, b, m;

	if (!PE_parse_boot_argn("deep_idle", &want, sizeof(want)) || want != 2) {
		return;
	}
	hw_lock_init(&bc_lock);
	bc_frame = ml_io_map(BC_FRAME_PHYS, PAGE_SIZE);
	a = *(volatile uint64_t *)(bc_frame + BC_CNTPCT);
	m = mach_absolute_time();
	b = *(volatile uint64_t *)(bc_frame + BC_CNTPCT);
	bc_offset = (int64_t)(a / 2 + b / 2) - (int64_t)m;
	*(volatile uint32_t *)(bc_frame + BC_CNTP_CTL) = 0;
	if (a == 0 || b <= a || b - a > 100000) {
		snprintf(line, sizeof(line), "hakios: deep idle off-mode NOT used: the broadcast timer's count does not run (%llu, %llu)\n", a, b);
	} else if ((bc_cpu = cpu_number()) < 0 || gic_v3_spi_attach(BC_INTID, false, bc_irq, NULL) != KERN_SUCCESS) {
		snprintf(line, sizeof(line), "hakios: deep idle off-mode NOT used: interrupt %d not attached\n", BC_INTID);
	} else {
		psci_off_on = true;
		if (!PE_parse_boot_argn("deep_idle_us", &psci_smp_deep_us, sizeof(psci_smp_deep_us))) {
			psci_smp_deep_us = 2500;
		}
		nanoseconds_to_absolutetime((uint64_t)psci_smp_deep_us * NSEC_PER_USEC, &psci_smp_deep_min);
		(void)PE_parse_boot_argn("deep_rail_us", &psci_rail_us, sizeof(psci_rail_us));
		nanoseconds_to_absolutetime((uint64_t)psci_rail_us * NSEC_PER_USEC, &psci_rail_min);
		snprintf(line, sizeof(line), "hakios: deep idle OFF-MODE ON: %#x from %u us (rail %u us), broadcast SPI %d to cpu %d (never off), offset %lld\n",
		    PSCI_OFF_STATE, psci_smp_deep_us, psci_rail_us, BC_INTID, bc_cpu, bc_offset);
	}
	loader_log_line(line);
}

/* arm_init_idle_cpu(): the core is back from off, MMU on, interrupts off */
void
psci_smp_idle_resume(void)
{
	int cpu = cpu_number();
	cpu_data_t *cdp = getCpuDatap();

	if (cpu < 0 || cpu >= MAX_CPUS) {
		return;
	}
	cdp->cpu_reset_handler = off_save[cpu].reset_handler;
	__builtin_arm_wsr64("ICC_SRE_EL1", __builtin_arm_rsr64("ICC_SRE_EL1") | 1);
	__builtin_arm_isb(ISB_SY);
	__builtin_arm_wsr64("ICC_AP1R0_EL1", 0);
	__builtin_arm_wsr64("ICC_PMR_EL1", 0xff);
	__builtin_arm_wsr64("ICC_BPR1_EL1", 0);
	__builtin_arm_wsr64("ICC_IGRPEN1_EL1", 1);
	__builtin_arm_wsr64("CNTKCTL_EL1", off_save[cpu].cntkctl);
	__builtin_arm_wsr64("CNTV_CVAL_EL0", off_save[cpu].cntv_cval);
	__builtin_arm_wsr64("CNTV_CTL_EL0", off_save[cpu].cntv_ctl);
	__builtin_arm_isb(ISB_SY);
	hw_lock_lock(&bc_lock, LCK_GRP_NULL);
	bc_mask &= ~(1u << cpu);
	bc_program_locked();
	hw_lock_unlock(&bc_lock);
	psci_smp_deep_idles[cpu]++;
	psci_smp_idle_len[cpu] = psci_smp_deep_min;     /* (it was idle that long at least) */
}

/* the core goes off, or returns here when the firmware did not take it there */
static void
psci_off_idle(int cpu, uint64_t next_pop)
{
	cpu_data_t *cdp = getCpuDatap();
	uint64_t entry = ml_static_vtop((vm_offset_t)&LowResetVectorBase);
	int64_t status;
	uint64_t now = mach_absolute_time();
	bool rail = psci_rail_us != 0 && next_pop - now >= psci_rail_min && psci_smp_idle_len[cpu] >= psci_rail_min;

	off_save[cpu].cntkctl = __builtin_arm_rsr64("CNTKCTL_EL1");
	off_save[cpu].cntv_cval = __builtin_arm_rsr64("CNTV_CVAL_EL0");
	off_save[cpu].cntv_ctl = __builtin_arm_rsr64("CNTV_CTL_EL0");
	off_save[cpu].reset_handler = cdp->cpu_reset_handler;
	hw_lock_lock(&bc_lock, LCK_GRP_NULL);
	bc_deadline[cpu] = next_pop;
	bc_mask |= 1u << cpu;
	bc_program_locked();
	hw_lock_unlock(&bc_lock);
	if (rail) {
		psci_smp_rail_idles[cpu]++;
	}
	cdp->cpu_reset_handler = (uintptr_t)ml_static_vtop((vm_offset_t)resume_idle_cpu);
	CleanPoC_DcacheRegion((vm_offset_t)&cdp->cpu_reset_handler, sizeof(cdp->cpu_reset_handler));
	CleanPoC_DcacheRegion((vm_offset_t)&off_save[cpu], sizeof(off_save[cpu]));
	__builtin_arm_dsb(DSB_SY);
	if (psci_smp_loader_entry != 0) {
		status = psci_call(PSCI_CPU_SUSPEND, rail ? PSCI_RAIL_STATE : PSCI_OFF_STATE, psci_smp_loader_entry, entry);
	} else {
		status = psci_call(PSCI_CPU_SUSPEND, rail ? PSCI_RAIL_STATE : PSCI_OFF_STATE, entry, 0);
	}
	/* here: not switched off (an interrupt came first), or refused */
	cdp->cpu_reset_handler = off_save[cpu].reset_handler;
	hw_lock_lock(&bc_lock, LCK_GRP_NULL);
	bc_mask &= ~(1u << cpu);
	bc_program_locked();
	hw_lock_unlock(&bc_lock);
	if (status != 0) {
		psci_off_on = false;
		psci_smp_deep_status = status;
	} else {
		psci_smp_off_returns[cpu]++;
	}
}

void
psci_smp_idle(uint64_t next_pop)
{
	int cpu = cpu_number();
	uint64_t now = mach_absolute_time(), t1;

	if (psci_off_on && cpu != bc_cpu && psci_smp_deep_min != 0 && cpu >= 0 && cpu < MAX_CPUS && next_pop > now &&
	    next_pop - now >= psci_smp_deep_min && psci_smp_idle_len[cpu] >= psci_smp_deep_min) {
		psci_off_idle(cpu, next_pop);
	} else if (psci_smp_deep_on && psci_smp_deep_min != 0 && cpu >= 0 && cpu < MAX_CPUS && next_pop > now &&
	    next_pop - now >= psci_smp_deep_min && psci_smp_idle_len[cpu] >= psci_smp_deep_min) {
		int64_t status = psci_call(PSCI_CPU_SUSPEND, psci_smp_deep_state, 0, 0);

		if (status == 0) {
			psci_smp_deep_idles[cpu]++;
		} else {
			psci_smp_deep_on = 0;
			psci_smp_deep_status = status;
			__builtin_arm_wfi();
		}
	} else {
		__builtin_arm_wfi();
	}
	t1 = mach_absolute_time();
	if (cpu >= 0 && cpu < MAX_CPUS) {
		psci_smp_idle_len[cpu] = t1 - now;
	}
}

/* at start-up: the boot-args, and whether the firmware has CPU_SUSPEND at all (PSCI_FEATURES) */
static void
psci_smp_deep_init(void)
{
	int64_t features;

	(void)PE_parse_boot_argn("deep_idle", &psci_smp_deep_on, sizeof(psci_smp_deep_on));
	(void)PE_parse_boot_argn("deep_idle_state", &psci_smp_deep_state, sizeof(psci_smp_deep_state));
	(void)PE_parse_boot_argn("deep_idle_us", &psci_smp_deep_us, sizeof(psci_smp_deep_us));
	features = psci_call(PSCI_FEATURES, PSCI_CPU_SUSPEND, 0, 0);
	if (psci_smp_deep_on == 2) {
		psci_smp_deep_on = 0;           /* (deep_idle=2: the off mode, psci_off_setup(), not this one) */
	}
	if (features < 0) {
		psci_smp_deep_on = 0;
	}
	if (psci_smp_deep_on) {
		nanoseconds_to_absolutetime((uint64_t)psci_smp_deep_us * NSEC_PER_USEC, &psci_smp_deep_min);
	}
	{
		extern void loader_log_line(const char *line);
		char line[120];

		snprintf(line, sizeof(line), "hakios: deep idle %s: CPU_SUSPEND features %lld, power_state %#x, from %u us idle\n",
		    psci_smp_deep_on ? "ON" : "off", features, psci_smp_deep_state, psci_smp_deep_us);
		loader_log_line(line);
	}
}

static const char *psci_error(int64_t status);

/*
 * The whole phone restarted by its firmware: it comes up as it does from the power key, in Android. The
 * way out when the loader is no longer there to return to (its USB gone while the kernel runs on), which
 * loader_return() would only hang in. Returns only if the firmware refuses.
 */
void
psci_system_reset(void)
{
	int64_t status = psci_call(PSCI_SYSTEM_RESET, 0, 0, 0);

	printf("psci: SYSTEM_RESET was refused: %s\n", psci_error(status));
}

static const char *
psci_error(int64_t status)
{
	static const char *const names[] = {
		"success", "not supported", "invalid parameters", "denied", "already on", "on pending",
		"internal failure", "not present", "disabled", "invalid address",
	};

	return (status <= 0 && status > -(int64_t)(sizeof(names) / sizeof(names[0]))) ? names[-status] : "?";
}

void
psci_smp_init(void)
{
	DTEntry chosen;
	void const *prop;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "psci-method", &prop, &size) == kSuccess &&
	    size >= 3 && strncmp((const char *)prop, "hvc", 3) == 0) {
		psci_smp_hvc = 1;
	}
	{
		extern void loader_log_line(const char *line);
		char line[120];
		int found = SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
		    SecureDTGetProperty(chosen, "hakios,secondary-entry", &prop, &size) == kSuccess;

		if (found && size == sizeof(uint64_t)) {
			memcpy(&psci_smp_loader_entry, prop, sizeof(psci_smp_loader_entry));
		}
		snprintf(line, sizeof(line), "hakios: psci_smp_init: secondary-entry %s, size %u, 0x%llx\n",
		    found ? "found" : "not found", found ? size : 0, psci_smp_loader_entry);
		loader_log_line(line);
	}
	psci_smp_deep_init();
}

/* A processor other than the boot processor says how far it has come. */
void
psci_smp_cpu_reached(uint32_t stage)
{
	os_atomic_store(&psci_smp_cpu_stage[cpu_number()], stage, release);
}

/* ... all the way: from GenericARMCPU::initCPU(), where the scheduler takes it. */
void
psci_smp_cpu_running(void)
{
	psci_smp_cpu_reached(PSCI_SMP_CPU_RUNNING);
	/*
	 * A core whose start was given up on, arriving after the others were told to stop: its own interrupt controller's
	 * start cleared the stop it was sent, and it would run on into the loader's next kernel. It stops here.
	 */
	if (os_atomic_load(&psci_smp_stopping, acquire)) {
		psci_smp_cpu_off();
	}
}

static void
psci_smp_clean_segment(const char *name)
{
	unsigned long size = 0;
	vm_offset_t start = (vm_offset_t)getsegdatafromheader(&_mh_execute_header, name, &size);

	if (start != 0 && size != 0) {
		CleanPoC_DcacheRegion(start, size);
	}
}

/*
 * Start a registered processor: the platform's half of cpu_start(). Waits until the core has
 * joined the scheduler, and says what became of it if it has not: on a phone the log is all
 * there is to go by.
 */
kern_return_t
psci_smp_start_cpu(int cpu)
{
	cpu_data_t *cdp = cpu_datap(cpu);
	uint32_t phys_id = cdp->cpu_phys_id, stage;
	uint64_t entry = ml_static_vtop((vm_offset_t)&LowResetVectorBase);
	uint64_t now, deadline;
	int64_t status;
	bool faulted = false;
	static bool psci_smp_init_done;

	/* (psci_smp_init() is not on every way here: read /chosen once, whoever starts the first core) */
	if (!psci_smp_init_done) {
		psci_smp_init_done = true;
		psci_smp_init();
		psci_off_setup();
	}

	/*
	 * What that core reads with its MMU off: the code and the page tables of start.s, and what
	 * the reset vector finds its way by (ResetHandlerData, CpuDataEntries, the boot arguments,
	 * cpu_ttep, psci_smp_hvc ...), all of it in the kernel's own segments; and the cpu data of
	 * every processor, which the reset vector goes through looking for its own.
	 * Clean, not flush: the processors that are running keep using all of it.
	 */
	psci_smp_start_fault.valid = 0;
	psci_smp_clean_segment("__TEXT");
	psci_smp_clean_segment("__DATA_CONST");
	psci_smp_clean_segment("__TEXT_EXEC");
	psci_smp_clean_segment("__DATA");
	psci_smp_clean_segment("__BOOTDATA");
	for (int other = 0; other <= ml_get_max_cpu_number(); other++) {
		if (cpu_datap(other) != NULL) {
			CleanPoC_DcacheRegion((vm_offset_t)cpu_datap(other), sizeof(cpu_data_t));
		}
	}
	__builtin_arm_dsb(DSB_SY);

	os_atomic_store(&psci_smp_cpu_stage[cpu], PSCI_SMP_CPU_ASKED, release);
	/*
	 * Counted among the started before the firmware is asked, not once it has answered: the core may run before
	 * CPU_ON comes back here (this thread can be preempted right after it), and a core that ends the system
	 * meanwhile (psci_smp_stop_others()) took itself for the only one and went on to the boot loader, or was
	 * not told to stop.
	 */
	os_atomic_or(&psci_smp_started, 1u << cpu, release);
	{
		extern void loader_log_line(const char *line);
		char line[120];
		snprintf(line, sizeof(line), "hakios: psci CPU_ON cpu %d (MPIDR 0x%x) at 0x%llx, kernel entry 0x%llx\n", cpu,
		    phys_id, psci_smp_loader_entry ? psci_smp_loader_entry : entry, entry);
		loader_log_line(line);
	}
	if (psci_smp_loader_entry != 0) {
		status = psci_call(PSCI_CPU_ON, phys_id, psci_smp_loader_entry, entry);
	} else {
		status = psci_call(PSCI_CPU_ON, phys_id, entry, 0);
	}
	if (status != 0) {
		os_atomic_andnot(&psci_smp_started, 1u << cpu, relaxed);
		os_atomic_store(&psci_smp_cpu_stage[cpu], 0, release);
		printf("psci: cpu %d (MPIDR 0x%x) was not started: the firmware answers %lld (%s)\n",
		    cpu, phys_id, status, psci_error(status));
		return KERN_FAILURE;
	}

	clock_interval_to_deadline(PSCI_SMP_START_SECONDS, NSEC_PER_SEC, &deadline);
	do {
		stage = os_atomic_load(&psci_smp_cpu_stage[cpu], acquire);
		if (stage >= PSCI_SMP_CPU_RUNNING) {
			return KERN_SUCCESS;
		}
		/* memory, not this processor's copy of it */
		FlushPoC_DcacheRegion((vm_offset_t)&psci_smp_start_fault, sizeof(psci_smp_start_fault));
		/*
		 * ... and the note of this core, by its MPIDR (Aff2 to Aff0, as the reset vector compares them): one
		 * whose start was given up on earlier can take its exception only now, while this one is waited for.
		 */
		faulted = psci_smp_start_fault.valid != 0 && (psci_smp_start_fault.mpidr & 0xFFFFFF) == (phys_id & 0xFFFFFF);
		if (faulted) {
			break;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
		now = mach_absolute_time();
	} while (now < deadline);

	if (faulted) {
		struct psci_smp_start_fault *f = &psci_smp_start_fault;
		uint64_t to_virtual = gVirtBase - gPhysBase;

		printf("psci: cpu %d (MPIDR 0x%llx) took an exception on its way in and has switched itself off: "
		    "ESR 0x%llx ELR 0x%llx FAR 0x%llx LR 0x%llx SP 0x%llx (ELR and LR as kernel addresses: 0x%llx 0x%llx)\n",
		    cpu, f->mpidr, f->esr, f->elr, f->far, f->lr, f->sp, f->elr + to_virtual, f->lr + to_virtual);
		os_atomic_andnot(&psci_smp_started, 1u << cpu, relaxed);        /* nothing of it is left to stop */
	} else {
		printf("psci: cpu %d (MPIDR 0x%x) was started %d seconds ago and has not joined: %s\n",
		    cpu, phys_id, PSCI_SMP_START_SECONDS,
		    stage >= PSCI_SMP_CPU_IN_KERNEL ? "it got as far as arm_init_cpu()" : "no sign of it since the firmware took the request");
	}
	return KERN_FAILURE;
}

/*
 * The calling processor switches itself off. Its interrupted work, if any, is abandoned where
 * it was: only for the end of the system.
 */
void
psci_smp_cpu_off(void)
{
	__builtin_arm_wsr("DAIFSet", DAIFSC_ALL);
	/* leave nothing behind that would interrupt a core that is no longer there */
	__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
	gic_v3_irq_cpu_shutdown();
	os_atomic_store(&psci_smp_cpu_stage[cpu_number()], PSCI_SMP_CPU_OFF, release);
	__builtin_arm_dsb(DSB_SY);

	(void) psci_call(PSCI_CPU_OFF, 0, 0, 0);
	for (;;) {
		__builtin_arm_wfi();    /* the firmware refused: stay out of the way all the same */
	}
}

static void
psci_smp_note(const char *what, int cpu)
{
	static const char prefix[] = "\npsci: cpu ";

	for (const char *c = prefix; *c; c++) {
		loader_log_putc(*c);
	}
	loader_log_putc((char)('0' + cpu));
	for (const char *c = what; *c; c++) {
		loader_log_putc(*c);
	}
}

/* Tell every core but this one to switch itself off (psci_smp_stop_here() is where they hear it). */
static void
psci_smp_stop_rest(void)
{
	int me = cpu_number(), max_cpu = ml_get_max_cpu_number();

	os_atomic_store(&psci_smp_stopping, true, release);
	__builtin_arm_dsb(DSB_SY);
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cpu != me && cdp != NULL && (cpu == psci_smp_boot_cpu() || (psci_smp_started & (1u << cpu)))) {
			gic_v3_irq_signal_stop(cdp->cpu_phys_id);
		}
	}
	/* for those that wait with their interrupts off (wait_while_mp_kdp_trap(), after a panic) */
	__builtin_arm_sev();
}

/*
 * The system is going back to the boot loader (loader_return()). Returns on the boot processor
 * only, once the other cores are off -- or have been given up on. On any other processor it
 * does not return: that one hands the job to the boot processor, which the loader's side of
 * the return belongs to, and switches itself off like the rest.
 */
void
psci_smp_stop_others(void)
{
	int me, max_cpu;
	uint64_t now, deadline;

	if (psci_smp_started == 0) {
		return;                 /* there is only this one */
	}
	__builtin_arm_wsr("DAIFSet", DAIFSC_ALL);
	me = cpu_number();
	max_cpu = ml_get_max_cpu_number();
	if (!os_atomic_cmpxchg(&psci_smp_stop_owner, -1, me, acq_rel) && psci_smp_stop_owner != me && me != psci_smp_boot_cpu()) {
		psci_smp_cpu_off();     /* another processor is at it already */
	}

	if (me != psci_smp_boot_cpu()) {
		/*
		 * Nobody is stopped before the boot processor has answered: a core that is switched
		 * off while it holds a lock the boot processor is waiting for would take the return
		 * with it.
		 */
		psci_smp_note(" ends the system: the return to the boot loader is the boot processor's to make\n", me);
		os_atomic_store(&psci_smp_boot_wanted, true, release);
		__builtin_arm_dsb(DSB_SY);
		gic_v3_irq_signal_stop(cpu_datap(psci_smp_boot_cpu())->cpu_phys_id);
		__builtin_arm_sev();
		now = mach_absolute_time();
		nanoseconds_to_absolutetime(PSCI_SMP_STOP_SECONDS * NSEC_PER_SEC, &deadline);
		deadline += now;
		while (!os_atomic_load(&psci_smp_stopping, acquire) && now < deadline) {
			now = mach_absolute_time();
		}
		if (!os_atomic_load(&psci_smp_stopping, acquire)) {
			/*
			 * It does not hear (stuck with its interrupts off). There is no return without
			 * it; a loader that watches from its own core will find the kernel silent and
			 * take the log as it is, and so this goes into the log.
			 */
			psci_smp_note(" cannot return to the boot loader and the boot processor does not answer: all cores stop here\n", me);
			psci_smp_stop_rest();
		}
		psci_smp_cpu_off();
	}

	psci_smp_stop_rest();
	now = mach_absolute_time();
	nanoseconds_to_absolutetime(PSCI_SMP_STOP_SECONDS * NSEC_PER_SEC, &deadline);
	deadline += now;
	for (int cpu = 0; cpu <= max_cpu; cpu++) {
		cpu_data_t *cdp = cpu_datap(cpu);

		if (cpu == me || cdp == NULL || !(psci_smp_started & (1u << cpu))) {
			continue;
		}
		while (now < deadline) {
			if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) == PSCI_SMP_CPU_OFF) {
				/* it has said it is going; the firmware knows when it has gone (if it can tell at all) */
				int64_t state = psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0);

				if (state == PSCI_AFFINITY_OFF || state < 0) {
					break;
				}
			}
			now = mach_absolute_time();
		}
		if (os_atomic_load(&psci_smp_cpu_stage[cpu], acquire) != PSCI_SMP_CPU_OFF &&
		    psci_call(PSCI_AFFINITY_INFO, cdp->cpu_phys_id, 0, 0) != PSCI_AFFINITY_OFF) {
			psci_smp_note(" did not stop: it is left running\n", cpu);
		}
	}
}

/*
 * Where a processor learns that the system is ending: the interrupt psci_smp_stop_rest() sends,
 * and the loop in which the processors wait while another one panics (they have their
 * interrupts off there). Comes back if there is nothing of the kind going on.
 */
void
psci_smp_stop_here(void)
{
	if (psci_smp_started == 0) {
		return;
	}
	if (cpu_number() != psci_smp_boot_cpu()) {
		if (os_atomic_load(&psci_smp_stopping, acquire)) {
			psci_smp_cpu_off();
		}
		return;
	}
	if (os_atomic_load(&psci_smp_boot_wanted, acquire) && !psci_smp_boot_busy) {
		psci_smp_boot_busy = true;
		loader_return();        /* stops the rest (psci_smp_stop_others()); back only if no loader listens */
		for (;;) {
			__builtin_arm_wfi();
		}
	}
}

#endif /* defined(GENERIC_PSCI_SMP) */


/*
 * The slower cores (ml_parse_cpu_topology(): an L2 access penalty, the loader's "small-core"; none with
 * boot-arg small_cores=0), for kernel work that streams through memory and should leave the faster
 * ones to the user interface (iokit/Kernel/MiniIOMobileFramebuffer.cpp): how many the topology has,
 * and the calling thread bound to the n-th of them that is up, which it then runs on. -1 when there
 * is no such core, and the thread is left as it was.
 */
#include <kern/processor.h>
#include <kern/sched_prim.h>

unsigned
hakios_slow_cores(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	unsigned count = 0;

	for (unsigned i = 0; i < topology->num_cpus; i++) {
		count += topology->cpus[i].l2_access_penalty != 0;
	}
	return count;
}

int
hakios_bind_slow_core(unsigned n)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	unsigned seen = 0;

	for (unsigned i = 0; i < topology->num_cpus; i++) {
		int cpu = (int)topology->cpus[i].cpu_id;
		processor_t processor;

		if (topology->cpus[i].l2_access_penalty == 0 || seen++ != n) {
			continue;
		}
		processor = cpu >= 0 && cpu < MAX_CPUS ? processor_array[cpu] : PROCESSOR_NULL;
		if (processor == PROCESSOR_NULL || processor->state < PROCESSOR_IDLE) {
			return -1;
		}
		thread_bind(processor);
		thread_block(THREAD_CONTINUE_NULL);     /* (onto it) */
		return cpu;
	}
	return -1;
}
