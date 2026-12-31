/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The backstop: a second interrupt, not the local APIC's, that finds a timer
 * interrupt lost (#1061).
 *
 * A processor whose timer lost its interrupt is found by another processor's
 * tick, which sends it a message for its queue (clock_event_lost_knock()).  A
 * processor alone has no other: halted when the interrupt is lost, it waits
 * for one that never comes, and running a thread that spins in user space it
 * never enters the kernel again -- callout_test [8] hung so at one processor,
 * and a boot of entry 14 at one processor over 1061-widen-master-tick-lost
 * stopped with act_test's spinner on the processor.  So the boot processor is
 * sent a second interrupt, from a device that keeps time of its own, and its
 * handler looks at its timer as the message's handler does, and sends every
 * other processor whose timer went by a second ago its message: a loss on
 * every processor at once is found too.
 *
 * ── WHICH DEVICE ─────────────────────────────────────────────────────
 * The RTC's periodic interrupt at 2 Hz, the slowest it has.  A boot processor
 * with nothing to run stops its tick (#1026), and is woken by the backstop as
 * often as it beats: twice a second by this one, and nineteen times by the
 * 8254, whose 16-bit count goes no slower.  Its flags stay set, and IRQ 8
 * high, until its register C is read, so one edge of its own lost would leave
 * it silent for good: the boot processor looks whether it beats, and reads
 * register C again when it has been silent a second past the beat that was due
 * (backstop_tick()).
 *
 * Where its interrupt does not come, the 8254's channel 0 in mode 2, the rate
 * generator: it reloads itself and pulses its output once a period, so that an
 * interrupt of its own lost costs one period and no more; silent, it is
 * started again.  It was the first of the two until #1026, and backstop=pit
 * on the command line asks for it first, so that its way is run by some boot.
 * Not the HPET: QEMU's sends no FSB message unless asked to, on its pc board
 * reaches I/O APIC input 2 alone, the 8254's, and choosing an input for a
 * comparator is not written (#593).
 *
 * Each is proved at the start, two of its interrupts waited for -- the RTC's
 * at 64 Hz, so that the boot does not wait a second for them -- or it is not
 * the backstop.  None is needed where the HPET's broadcast is the clock, whose
 * deadline is no processor's own, or with no TSC rate, by which a deadline is
 * armed and a loss measured; where one is needed and none came, that is said
 * WRONG.  Its pin is the clock's (IOAPIC_OWNER_CLOCK), which no line a task
 * asks for can take (#600).
 */

#include <stdint.h>

#include <kern/cpu_number.h>		/* master_cpu */
#include <power_save.h>			/* machine_idle_note */
#include <kern/misc_protos.h>		/* printf */
#include <mach/host_info.h>		/* HOST_TIME_BACKEND_* */
#include <machine_time.h>		/* machine_time_info */
#include <sync/barrier.h>		/* smp_wmb, smp_rmb */

#include <cpu/acpi.h>
#include <cpu/ioapic.h>
#include <cpu/iommu.h>			/* iommu_names_apic_id */
#include <cpu/lapic.h>
#include <cpu/regs.h>			/* cpu_pause */
#include <cpu/smp.h>			/* cpu_to_apic */
#include <trap/trap.h>
#include <time/backstop.h>
#include <time/clock_event.h>
#include <time/pit.h>
#include <time/rtc.h>
#include <time/tsc.h>
#include <x86_64/boot/bootarg.h>	/* backstop=pit (#1026) */

#define	BACKSTOP_PIT_HZ		19	/* about the slowest its count gives */
#define	BACKSTOP_RTC_HZ		2	/* the slowest it has */
#define	BACKSTOP_WAIT_MS	500	/* for two, to prove it */
#define	BACKSTOP_SILENT_MS	1000	/* past a beat due, and mended */
#define	BACKSTOP_LOOK_GAP_MS	100	/* the master away this long: no judgement */
#define	BACKSTOP_SAID		4	/* the first mendings said, the rest counted */

static volatile unsigned	source = BACKSTOP_NONE;
static volatile int		proved;		/* two of its interrupts came */
static uint32_t			gsi;
static volatile uint64_t	beats;		/* its interrupts, on the boot processor */
static uint64_t			seen_beats;	/* backstop_tick()'s last look */
static uint64_t			seen_tsc;
static uint64_t			silence_from;	/* seen_tsc, until a mending */
static uint64_t			beat_tsc;	/* the look that saw it beat */
static uint64_t			last_look;	/* backstop_tick()'s last */
static uint64_t			look_gap_max;	/* the longest gap in the silence */
static volatile uint32_t	mended;		/* silences mended, the machine's */
static volatile uint32_t	mended_said;
static uint32_t			mended_ms[BACKSTOP_SAID];	/* how long silent */
static uint32_t			mended_gap_ms[BACKSTOP_SAID];	/* looked every */
static volatile uint32_t	mended_asked;	/* callout_test [9]'s */
static volatile uint32_t	mended_unseen;	/* with the master asleep */
static volatile uint32_t	still;		/* the RTC's own silences */
static volatile uint32_t	still_said;
static uint32_t			still_ms[BACKSTOP_SAID];
static int			still_came[BACKSTOP_SAID];
static unsigned			mended_row;	/* since it beat last */
static volatile int		gone;		/* 1 to be said, 2 said */
static volatile int		silence_asked;
static volatile int		skip_ack;
static const char		*why_none = "not started";
static const char		*why_pit = "not tried";	/* why the 8254 is not it */
static const char		*why_rtc = "not tried";	/* why the RTC is not it */
static int			pit_asked;	/* backstop=pit (#1026) */

/*
 * The interrupt, on the boot processor.  The RTC's register C read first,
 * which lowers IRQ 8 for its next edge -- not where callout_test [9] asked
 * for the line to be left high; then the acknowledgement, only for one that
 * really arrived (#748); then the timers looked at.
 */
static void
backstop_intr(struct trap_frame *frame)
{
	if (source == BACKSTOP_RTC) {
		if (skip_ack)
			skip_ack = 0;
		else
			(void) rtc_periodic_ack();
	}
	if (!trap_in_replay())
		lapic_eoi();
	beats++;
	clock_event_backstop_check(frame);
}

void
backstop_init(void)
{
	trap_set_handler(BACKSTOP_VECTOR, backstop_intr);
}

/*
 * One device tried: its line low, its pin claimed and routed to the boot
 * processor, the device started, and two of its interrupts waited for -- or
 * the device stopped again, its pin given back, and the reason kept.
 */
static int
backstop_try(unsigned src, const char **why)
{
	uint8_t		isa = src == BACKSTOP_PIT ? 0 : 8;
	uint32_t	g = acpi_irq_to_gsi(isa);
	uint32_t	apic = cpu_to_apic((unsigned) master_cpu);
	uint64_t	rate = tsc_hz(), t0, b0, budget;
	unsigned	holder = IOAPIC_OWNER_NONE;

	if (!ioapic_owns(g)) {
		*why = "its ISA line arrives on no input of the I/O APIC";
		return (0);
	}
	if (!iommu_names_apic_id(apic)) {
		*why = "the boot processor's APIC id is one no I/O APIC entry "
		       "names here (#659)";
		return (0);
	}
	source = src;
	if (src == BACKSTOP_RTC)
		(void) rtc_periodic_ack();	/* low before it is routed */
	if (!ioapic_claim_route(g, IOAPIC_OWNER_CLOCK, BACKSTOP_VECTOR, apic,
				acpi_irq_flags(isa), &holder)) {
		source = BACKSTOP_NONE;
		*why = "its input is held by another owner";
		return (0);
	}
	b0 = beats;
	if (src == BACKSTOP_PIT) {
		if (!pit_periodic_start(BACKSTOP_PIT_HZ)) {
			ioapic_release(g, IOAPIC_OWNER_CLOCK);
			source = BACKSTOP_NONE;
			*why = "its channel 0 refused the rate";
			return (0);
		}
	} else
		rtc_periodic_start(1);
	budget = BACKSTOP_WAIT_MS * rate / 1000;
	t0 = rdtsc();
	while (beats - b0 < 2 && rdtsc() - t0 < budget)
		cpu_pause();
	if (beats - b0 >= 2) {
		if (src == BACKSTOP_RTC)
			rtc_periodic_start(0);	/* and now its 2 Hz */
		gsi = g;
		seen_tsc = rdtsc();
		beat_tsc = seen_tsc;
		silence_from = seen_tsc;
		seen_beats = beats;
		smp_wmb();		/* the look's start before the look */
		proved = 1;
		return (1);
	}
	if (src == BACKSTOP_PIT)
		pit_periodic_stop();
	else
		rtc_periodic_stop();
	ioapic_release(g, IOAPIC_OWNER_CLOCK);
	source = BACKSTOP_NONE;
	*why = "its interrupts did not come in 500 ms";
	return (0);
}

/* One of the two, tried, and said if it is the backstop. */
static int
backstop_is(unsigned src)
{
	if (src == BACKSTOP_PIT) {
		if (pit_refusal() != 0) {
			why_pit = pit_refusal();
			return (0);
		}
		if (!backstop_try(BACKSTOP_PIT, &why_pit))
			return (0);
		printf("clock_event: the backstop: the 8254's channel 0 at %u "
		       "Hz, on GSI %u to cpu %d%s%s: a timer interrupt lost is "
		       "found a second after its deadline (#1061)\n",
		       BACKSTOP_PIT_HZ, gsi, master_cpu,
		       pit_asked ? ", as backstop=pit asks" : ", the RTC not: ",
		       pit_asked ? "" : why_rtc);
		return (1);
	}
	if (!backstop_try(BACKSTOP_RTC, &why_rtc))
		return (0);
	printf("clock_event: the backstop: the RTC's periodic interrupt at 2 "
	       "Hz, on GSI %u to cpu %d%s%s: a timer interrupt lost is found a "
	       "second after its deadline, or a beat later (#1061)\n", gsi,
	       master_cpu, pit_asked ? ", the 8254 not: " : "",
	       pit_asked ? why_pit : "");
	return (1);
}

void
backstop_start(void)
{
	struct machine_time_info	t;

	machine_time_info(&t);
	if (t.backend != HOST_TIME_BACKEND_TSC_DEADLINE &&
	    t.backend != HOST_TIME_BACKEND_LAPIC) {
		why_none = t.backend == HOST_TIME_BACKEND_HPET ?
			   "the clock is the HPET's broadcast, whose deadline is "
			   "no processor's own" : "no clock of a processor's own";
		printf("clock_event: no backstop: %s (#1061)\n", why_none);
		return;
	}
	if (t.tsc_hz == 0) {
		why_none = "no TSC rate, by which a deadline is armed and a "
			   "loss measured";
		printf("clock_event: no backstop: %s (#1061)\n", why_none);
		return;
	}
	if (!ioapic_present()) {
		why_none = "no I/O APIC to route a device's interrupt through";
		printf("clock_event: no backstop: %s: a timer interrupt lost by "
		       "a processor alone is found by nothing -- WRONG "
		       "(#1061)\n", why_none);
		return;
	}
	pit_asked = boot_word("backstop", "pit") == 1;
	if (backstop_is(pit_asked ? BACKSTOP_PIT : BACKSTOP_RTC) ||
	    backstop_is(pit_asked ? BACKSTOP_RTC : BACKSTOP_PIT))
		return;
	why_none = "neither the RTC nor the 8254";
	printf("clock_event: no backstop: the RTC not, %s; the 8254 not, %s: a "
	       "timer interrupt lost by a processor alone is found by nothing "
	       "-- WRONG (#1061)\n", why_rtc, why_pit);
}

void
backstop_tick(void)
{
	uint64_t	rate = tsc_hz(), now, b, gap, silent;
	uint32_t	k;
	int		beat, away, beaten = 1, coming = 0;
	uint8_t		flags;

	/*
	 * Not before it was proved: while a device is tried its interrupts are
	 * still to come, and a look then found it silent since the boot.
	 */
	if (!proved || rate == 0)
		return;
	b = beats;
	now = rdtsc();
	gap = last_look != 0 && now > last_look ? now - last_look : 0;
	last_look = now;
	if (gap > look_gap_max)
		look_gap_max = gap;
	/*
	 * 🔴 A LOOK LONG AFTER THE ONE BEFORE JUDGES NOTHING.  The master took
	 * no tick in between -- its interrupts off, its level raised, or its
	 * host not running it -- and the device's interrupt may come in after
	 * this look, whatever its vector says of the order.  In the giro of
	 * #1061's union, under TCG at one processor on OMEGA with every
	 * processor busy, a tick came 1084 ms after its deadline, its look found
	 * the 8254 silent since before it, and the backstop said WRONG of a
	 * boot whose 8254 beat on: 1 boot of about 490 with the backstop there,
	 * none of 6688 on GitHub's runners.  So the silence is counted again
	 * from this look, and a silence said is one the master watched, looking
	 * every BACKSTOP_LOOK_GAP_MS at least -- the line says how long, and how
	 * often it looked.
	 *
	 * 🔑 AND IS MENDED ALL THE SAME (#1026).  With its tick stopped the
	 * master looks when an interrupt of its queue's brings it here, some
	 * times a second, so that every look is a long time after the one
	 * before, and a backstop that had gone silent stayed so for as long as
	 * the master slept -- when its timer has nothing but the backstop.  So
	 * where the same has gone by since the look that saw it beat last, it
	 * is started again and nothing is said: counted for the census, and no
	 * harm to one that was about to beat.
	 */
	beat = b != seen_beats || now < seen_tsc;
	away = gap >= BACKSTOP_LOOK_GAP_MS * rate / 1000;
	if (beat) {
		beat_tsc = now;
		mended_row = 0;
	}
	if (beat || away) {
		seen_beats = b;
		seen_tsc = now;
		silence_from = now;
		look_gap_max = 0;
	}
	/*
	 * A second past the beat that was due: of the RTC's two in a second one
	 * that comes late, or one that its host never gave, is no silence, as
	 * none of the 8254's nineteen was.
	 */
	silent = (BACKSTOP_SILENT_MS + 1000 / (source == BACKSTOP_RTC ?
		  BACKSTOP_RTC_HZ : BACKSTOP_PIT_HZ)) * rate / 1000;
	if (now - (away ? beat_tsc : seen_tsc) < silent)
		return;
	/*
	 * 🔴 AN RTC THAT HAS NOT BEATEN HAS LOST NO INTERRUPT (#1026).  Its
	 * register C has the flag of every beat since it was read last: with
	 * none there the clock itself stood still.  A guest's does while its
	 * host does not run what emulates it, and the processors run on: a
	 * boot on OMEGA, whose disk kept every guest waiting, said WRONG so of
	 * 1509 ms, and so did one whose QEMU had its main thread alone stopped
	 * for 2.5 s.  The 8254, the backstop until then, is KVM's own, and no
	 * thread of QEMU's keeps it.  Nor is an interrupt lost that is at this
	 * processor's APIC as it looks: the clock beat late, and this handler
	 * holds it up.  Those are said as what they are, and counted apart.
	 *
	 * Where the flag has not raised the line, the clock is started again:
	 * somebody else's write to its registers stops it as well.
	 */
	if (source == BACKSTOP_RTC) {
		flags = rtc_periodic_ack();
		beaten = (flags & RTC_C_PERIODIC) != 0;
		coming = lapic_requested(BACKSTOP_VECTOR);
		if (!(flags & RTC_C_RAISED))
			rtc_periodic_start(0);
	} else
		(void) pit_periodic_start(BACKSTOP_PIT_HZ);
	seen_tsc = now;
	beat_tsc = now;
	if (++mended_row == BACKSTOP_SAID && gone == 0) {
		gone = 1;
		machine_idle_note();
	}
	if (silence_asked) {
		silence_asked = 0;
		mended_asked++;
	} else if (away) {
		mended_unseen++;
	} else if (!beaten || coming) {
		k = still;
		if (k < BACKSTOP_SAID) {
			still_ms[k] = (uint32_t)
			    ((now - silence_from) / (rate / 1000));
			still_came[k] = coming;
		}
		smp_wmb();		/* the figures before the count */
		still = k + 1;
		machine_idle_note();
	} else {
		k = mended;
		if (k < BACKSTOP_SAID) {
			mended_ms[k] = (uint32_t)
			    ((now - silence_from) / (rate / 1000));
			mended_gap_ms[k] = (uint32_t)
			    (look_gap_max / (rate / 1000));
		}
		smp_wmb();		/* the figures before the count */
		mended = k + 1;
		machine_idle_note();
	}
	silence_from = now;
	look_gap_max = 0;
}

/*
 * Before the machine is reset (cpu/reset.c), interrupts off: the 8254's
 * channel 0 stopped, or the RTC's registers put back as the firmware left
 * them.  Its pin is left: nothing routes after this.
 */
void
backstop_stop(void)
{
	if (source == BACKSTOP_PIT)
		pit_periodic_stop();
	else if (source == BACKSTOP_RTC)
		rtc_periodic_stop();
	proved = 0;
}

unsigned
backstop_source(void)
{
	return (source);
}

const char *
backstop_name(void)
{
	return (source == BACKSTOP_PIT ? "the 8254" :
		source == BACKSTOP_RTC ? "the RTC" : "no backstop");
}

uint64_t
backstop_interrupts(void)
{
	return (beats);
}

uint32_t
backstop_mended(void)
{
	return (mended);
}

uint32_t
backstop_mended_asked(void)
{
	return (mended_asked);
}

uint32_t
backstop_mended_unseen(void)
{
	return (mended_unseen);
}

uint32_t
backstop_still(void)
{
	return (still);
}

const char *
backstop_why_none(void)
{
	return (source == BACKSTOP_NONE ? why_none : (const char *) 0);
}

/*
 * The silences the boot processor's tick mended, the machine's own and not a
 * test's: each of the first BACKSTOP_SAID said once, WRONG -- a device's
 * interrupt that stopped coming is what #1061 is about -- by whoever moves
 * mended_said past it.  The RTC's own, which had not beaten, are said as well,
 * and are not WRONG (#1026) -- but for a backstop that has not beaten once in
 * all of BACKSTOP_SAID of them, whoever's: a loss is found by nothing then.
 * Thread context, one a call, from clock_event_report_piece(): nonzero when it
 * has said one.
 */
static const char *
backstop_nth(uint32_t s)
{
	return (s == 0 ? "st" : s == 1 ? "nd" : s == 2 ? "rd" : "th");
}

int
backstop_report_piece(void)
{
	uint32_t	k = mended, s;

	smp_rmb();
	while ((s = mended_said) < k && s < BACKSTOP_SAID)
		if (__sync_bool_compare_and_swap(&mended_said, s, s + 1)) {
			printf("clock_event: the backstop, %s, was silent %u ms "
			       "while the master looked every %u ms at most: %s, "
			       "the %u%s time -- WRONG (#1061)\n",
			       backstop_name(), mended_ms[s], mended_gap_ms[s],
			       source == BACKSTOP_RTC ?
			       "its register C read again" :
			       "its channel 0 started again", s + 1,
			       backstop_nth(s));
			return 1;
		}
	k = still;
	smp_rmb();
	while ((s = still_said) < k && s < BACKSTOP_SAID)
		if (__sync_bool_compare_and_swap(&still_said, s, s + 1)) {
			printf("clock_event: the backstop, the RTC, did not "
			       "beat for %u ms, and none of its interrupts "
			       "was lost: %s, the %u%s time (#1026)\n",
			       still_ms[s], still_came[s] ?
			       "its next one came as the master looked" :
			       "its register C had no flag, and it was started "
			       "again", s + 1, backstop_nth(s));
			return 1;
		}
	if (gone == 1 && __sync_bool_compare_and_swap(&gone, 1, 2)) {
		printf("clock_event: the backstop, %s, has not beaten since it "
		       "was mended %u times: a timer interrupt lost by a "
		       "processor alone is found by nothing -- WRONG (#1026)\n",
		       backstop_name(), BACKSTOP_SAID);
		return 1;
	}
	return 0;
}

/*
 * callout_test [9]: a silence asked for -- the RTC's next interrupt leaving
 * register C unread, as a lost edge leaves its line high; the 8254's channel
 * 0 stopped, as a stray program of it would leave it -- for the tick to mend,
 * and counted as the test's.  0 where there is no backstop.
 */
/*
 * callout_test [9]: a silence asked for that never came -- the RTC giving its
 * interrupts with register C unread, where the I/O APIC takes each raise of a
 * line still high as a new edge, as QEMU's own does under TCG and with
 * kernel-irqchip=split -- taken back, so that a later silence is the
 * machine's and said.
 */
void
backstop_silence_cancel(void)
{
	skip_ack = 0;
	silence_asked = 0;
}

int
backstop_silence(void)
{
	if (!proved)
		return (0);
	silence_asked = 1;
	if (source == BACKSTOP_RTC)
		skip_ack = 1;
	else
		pit_periodic_stop();
	return (1);
}
