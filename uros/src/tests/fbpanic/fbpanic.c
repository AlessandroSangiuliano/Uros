/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * fbpanic -- a panic while a task holds the framebuffer (#499).  The kernel's
 * console steps back from the framebuffer while a task maps it, and the way
 * down takes the screen back for a panic (decided 05/12/2026): halt_cpu()
 * repaints, from its grid of cells, what the console said meanwhile, the panic
 * included, so that scripts/fbcons-readback.py reads the panic off the screen.
 *
 * It waits for the display's driver, bootfb, to hold the screen -- its control
 * port checked in, which chora does once bootfb's attach has mapped the
 * framebuffer -- says so, and asks the kernel for the debugger: host_reboot()
 * with HOST_REBOOT_DEBUGGER, on the master host port its line's -H gives it.
 * The debugger is not armed, so Debugger() panics (#428).
 *
 * The last of fbpanic.conf; the panic ends the run.  NOT ASKED without a
 * display device.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach/mach_host.h>		/* host_reboot() */
#include <mach/host_reboot.h>		/* HOST_REBOOT_DEBUGGER */
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <servers/netname_wait.h>
#include <stdio.h>
#include <string.h>
#include <sa_mach.h>			/* printf_init */

#include "hal.h"			/* MIG: hal_list_devices */
#include "hal_server.h"			/* struct hal_device_info */

#define WAIT_MS		10000
#define STEP_MS		100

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
			*bdf = d[i].bus << 8 | d[i].slot << 3 | d[i].func;
			found = 1;
		}
	if (cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);
	return found;
}

int
main(int argc, char **argv)
{
	mach_port_t	host = MACH_PORT_NULL, device = MACH_PORT_NULL;
	mach_port_t	wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t	security = MACH_PORT_NULL, hal = MACH_PORT_NULL;
	mach_port_t	control = MACH_PORT_NULL;
	unsigned int	bdf = 0, waited;
	char		want[64];
	kern_return_t	kr;
	int		n;

	(void)argc;
	(void)argv;
	kr = bootstrap_ports(bootstrap_port, &host, &device, &wired, &paged,
			     &security);
	printf_init(device);
	printf("fbpanic: started\n");
	if (kr != KERN_SUCCESS || !MACH_PORT_VALID(host)) {
		printf("fbpanic: no master host port (0x%x), and its line carries "
		       "-H -- WRONG\n", kr);
		return 0;
	}
	if (netname_wait(name_server_port, "hal", &hal) != KERN_SUCCESS) {
		printf("fbpanic: the HAL never registered -- WRONG\n");
		return 0;
	}
	n = find_display(hal, &bdf);
	if (n <= 0) {
		printf("fbpanic: NOT ASKED -- %s\n", n < 0 ?
		       "the HAL could not be asked" :
		       "the HAL names no display device");
		return 0;
	}
	(void)snprintf(want, sizeof(want), "bootfb@%02x:%02x.%x", bdf >> 8,
		       (bdf >> 3) & 0x1f, bdf & 7);
	for (waited = 0; waited <= WAIT_MS; waited += STEP_MS) {
		if (netname_look_up(name_server_port, "", want, &control) ==
		    KERN_SUCCESS)
			break;
		control = MACH_PORT_NULL;
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, STEP_MS);
	}
	if (!MACH_PORT_VALID(control)) {
		printf("fbpanic: %s never checked its control port in, so nothing "
		       "holds the screen -- WRONG\n", want);
		return 0;
	}
	printf("fbpanic: %s holds the screen; asking the kernel for its "
	       "debugger, not armed, so that it panics (#499)\n", want);
	kr = host_reboot(host, HOST_REBOOT_DEBUGGER);
	printf("fbpanic: host_reboot() came back, 0x%x, and the kernel did not "
	       "panic -- WRONG\n", kr);
	return 0;
}
