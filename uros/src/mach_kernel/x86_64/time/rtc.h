/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * The battery-backed clock's periodic interrupt (#1061), for the backstop of
 * the timer interrupts where the 8254 does not count (time/backstop.c).  The
 * time of day is read through <kern/posixtime.h>.
 */

#ifndef _X86_64_TIME_RTC_H_
#define _X86_64_TIME_RTC_H_

#include <stdint.h>

/*
 * At 2 Hz, its flags read away first.  Each interrupt is lowered by reading
 * register C, which rtc_periodic_ack() does and answers: until it is read the
 * next one does not come.
 */
void	rtc_periodic_start(void);
uint8_t	rtc_periodic_ack(void);
void	rtc_periodic_stop(void);

#endif	/* _X86_64_TIME_RTC_H_ */
