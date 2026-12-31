/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The backstop: a second interrupt, not the local APIC's, that finds a timer
 * interrupt lost (#1061).  See backstop.c.
 */

#ifndef _X86_64_TIME_BACKSTOP_H_
#define _X86_64_TIME_BACKSTOP_H_

#include <stdint.h>

/* Its vector: class fourteen, the tick's own (<trap/trap.h>'s plan). */
#define BACKSTOP_VECTOR		0xE4

/* What it is, once started. */
#define BACKSTOP_NONE		0
#define BACKSTOP_PIT		1	/* the 8254's channel 0, mode 2 */
#define BACKSTOP_RTC		2	/* the RTC's periodic interrupt */

/* Its handler into the table: clock_event_init(), on the boot processor. */
void		backstop_init(void);

/*
 * Chosen, routed to the boot processor and proved to arrive, once, in thread
 * context with interrupts on: machine_processors_ready(), after the
 * self-tests that count interrupts in short windows.  Says what it is.
 */
void		backstop_start(void);

/*
 * The boot processor's tick, or with that stopped the interrupts of its queue
 * (#1026): whether the backstop still beats, and if it has been silent a
 * second past the beat that was due, the RTC's register C read again, or the
 * 8254 started again -- counted, and said WRONG where the processor watched
 * all of it, but for an RTC that had not beaten.  Interrupts off.
 */
void		backstop_tick(void);

/* Before a reset: the device stopped, the RTC's registers as found. */
void		backstop_stop(void);

/* For the census and the reports. */
unsigned	backstop_source(void);
const char	*backstop_name(void);
uint64_t	backstop_interrupts(void);
uint32_t	backstop_mended(void);		/* the machine's silences */
uint32_t	backstop_mended_asked(void);	/* callout_test [9]'s */
uint32_t	backstop_mended_unseen(void);	/* the master asleep (#1026) */
uint32_t	backstop_still(void);		/* the RTC's own (#1026) */
const char	*backstop_why_none(void);
void		backstop_drain_report(void);	/* thread context */

/*
 * callout_test [9]: a silence asked for, for the boot processor's tick to
 * mend -- the RTC's next interrupt leaving register C unread, as a lost edge
 * leaves its line high; the 8254's channel 0 stopped.  0 where there is no
 * backstop.
 */
int		backstop_silence(void);
void		backstop_silence_cancel(void);	/* one that never came */

#endif	/* _X86_64_TIME_BACKSTOP_H_ */
