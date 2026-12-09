/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * bootfb_test -- the HAL gives the display device to bootfb, the module of
 * chora for the framebuffer the loader lit, and it keeps it (#970).
 *
 *   [1] the HAL names a display device; within ten seconds bootfb's chora
 *       checks its control port in as bootfb@BB:DD.F, which chora does only
 *       once its module has taken the device; and the HAL says that driver
 *       is running and was started once.  The HAL's "running" alone says
 *       its chora was started, not that bootfb took anything.
 *
 * What bootfb did with the screen is said by bootfb and by the kernel -- its
 * line, and the console's saying that it handed the framebuffer over -- and the
 * merge test reads them beside this one (verdict bootfb).  Before display_test in
 * bootfb.conf, which binds the session bootfb serves and whose count ends the
 * run.  NOT ASKED, and 0 of 0, without a display device.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach_init.h>			/* name_server_port */
#include <mach/task_name.h>		/* URMACH_TASK_NAME_MAX */
#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <stdio.h>
#include <string.h>

#include "hal.h"			/* MIG: hal_list_devices, the driver's */
#include "hal_server.h"			/* struct hal_device_info, HAL_DRIVER_* */

#define WAIT_MS		10000
#define STEP_MS		100

static unsigned int
bdf_of(const struct hal_device_info *d)
{
	return (unsigned int)(d->bus << 8 | d->slot << 3 | d->func);
}

/* The first display device the HAL lists: 1, 0 for none, -1 unasked. */
static int
find_display(mach_port_t hal, unsigned int *bdf)
{
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0;
	int			found = 0;

	if (hal_list_devices(hal, &data, &cnt, &n) != KERN_SUCCESS)
		return -1;
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n && !found; i++)
		if ((d[i].class_rev >> 24) == PCI_CLASS_DISPLAY) {
			*bdf = bdf_of(&d[i]);
			found = 1;
		}
	if (cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);
	return found;
}

int
main(int argc, char **argv)
{
	mach_port_t		hal = MACH_PORT_NULL;
	unsigned int		bdf = 0, waited;
	char			name[URMACH_TASK_NAME_MAX];	/* a task's name, filled */
	mach_msg_type_number_t	len;
	char			want[sizeof(name)];
	int			n, state = 0, starts = 0, named = 0, checked_in = 0;

	(void)argc;
	(void)argv;
	printf("bootfb_test: started\n");

	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS) {
		printf("bootfb_test: [1] the HAL never registered -- WRONG\n");
		printf("bootfb_test: 0 of 1 arms passed -- WRONG\n");
		return 0;
	}
	n = find_display(hal, &bdf);
	if (n <= 0) {
		printf("bootfb_test: NOT ASKED -- %s\n", n < 0 ?
		       "the HAL could not be asked" :
		       "the HAL names no display device");
		printf("bootfb_test: 0 of 0 arms passed\n");
		return 0;
	}
	(void)snprintf(want, sizeof(want), "bootfb@%02x:%02x.%x", bdf >> 8,
		       (bdf >> 3) & 0x1f, bdf & 7);

	/* [1] */
	for (waited = 0; waited <= WAIT_MS; waited += STEP_MS) {
		mach_port_t control = MACH_PORT_NULL;

		if (netname_look_up(name_server_port, "", want, &control) ==
		    KERN_SUCCESS) {
			(void)mach_port_deallocate(mach_task_self(), control);
			checked_in = 1;
			break;
		}
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, STEP_MS);
	}
	memset(name, 0, sizeof(name));
	len = sizeof(name);
	if (hal_get_device_driver(hal, bdf >> 8, (bdf >> 3) & 0x1f, bdf & 7,
				  name, &len) != KERN_SUCCESS)
		len = 0;
	name[len < sizeof(name) ? len : sizeof(name) - 1] = '\0';
	named = strcmp(name, want) == 0;
	if (hal_get_driver_state(hal, bdf >> 8, (bdf >> 3) & 0x1f, bdf & 7,
				 &state, &starts) != KERN_SUCCESS)
		state = starts = -1;
	if (checked_in && named && state == HAL_DRIVER_RUNNING && starts == 1) {
		printf("bootfb_test: [1] the display device at %02x:%02x.%x is "
		       "driven by %s, its control port checked in after %u ms, "
		       "running, started once\n", bdf >> 8, (bdf >> 3) & 0x1f,
		       bdf & 7, want, waited);
		printf("bootfb_test: 1 of 1 arms passed\n");
	} else {
		printf("bootfb_test: [1] after %u ms %s checked its control port "
		       "in%s, and the display device at %02x:%02x.%x is driven by "
		       "'%s', in state %d, started %d time(s), where %s running "
		       "and started once was asked -- WRONG\n", waited, want,
		       /* not judged here (#839) */
		       checked_in ? "" : " NOT", bdf >> 8, (bdf >> 3) & 0x1f,
		       bdf & 7, name, state, starts, want);
		printf("bootfb_test: 0 of 1 arms passed -- WRONG\n");
	}
	return 0;
}
