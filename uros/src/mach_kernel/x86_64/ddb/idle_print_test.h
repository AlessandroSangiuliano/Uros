/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * idle_print_test: a thread handed to an idle processor that prints does not
 * wait for its printing (#849).  Every development boot, from
 * machine_processors_ready().
 */
#ifndef	_X86_64_DDB_IDLE_PRINT_TEST_H_
#define	_X86_64_DDB_IDLE_PRINT_TEST_H_

void	idle_print_test(void);

#endif	/* _X86_64_DDB_IDLE_PRINT_TEST_H_ */
