/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * cap_test.h -- what cap_test's two files share: the window that a wait is measured in, and
 * the arms on block_device_server, which main() asks where there is one (#968).
 */

#ifndef _CAP_TEST_H_
#define _CAP_TEST_H_

#include <stdint.h>
#include <mach.h>
#include <mach/clock_types.h>

/* A window is a time, read on the realtime clock (#1009): see cap_test.c. */
struct ct_window {
    tvalspec_t t0;
    int        clocked;
    unsigned   waits;
    unsigned   step_ms;
};

/* The capability clock's nanoseconds, or 0: [50] and [54]. */
uint64_t ct50_now(mach_port_t clk);

void	ct_window_start(struct ct_window *w, unsigned step_ms);
long	ct_window_ms(struct ct_window *w);
int	ct_window_over(struct ct_window *w, unsigned limit_ms);
int	ct_window_spent(struct ct_window *w, unsigned limit_ms);
void	ct_window_wait(struct ct_window *w);

/* 1 passed, 0 WRONG, said arm by arm. */
int	the_block_servers_handles(mach_port_t device_port);
int	the_block_servers_dma(mach_port_t device_port);

#endif /* _CAP_TEST_H_ */
