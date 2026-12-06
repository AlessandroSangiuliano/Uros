/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_test -- gpu_server on x86-64, the control plane above the display's
 * module, as a client of libgpu_console sees it (#499, #970).
 *
 *   [1] gpu_console_init() finds "gpu" and a capability to write text;
 *   [2] gpu_server names a device whose back-end is its display module,
 *       attached, with one display: the session on the display's driver;
 *   [3] a line on the log's surface, 0, one on VT 1's, the switch to VT 1,
 *       and text_sync() answered once all of it is drawn.  The two lines are
 *       said on the wire as well: scripts/fbcons-readback.py reads VT 1's
 *       line on the screen and must not read the log's.
 *
 * The last of gpu.conf, so that its last line ends the run.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <stdio.h>
#include <string.h>

#include <libcap.h>			/* cap_request() */
#include <gpu_console.h>		/* libgpu_console */
#include "gpu_server.h"			/* MIG: gpu_server.defs's client half */
#include <gpu/gpu_types.h>		/* struct gpu_device_info, the cap's */

#define ARMS		3
#define WAIT_MS		10000
#define STEP_MS		100

static const char log_line[] =
	"gpu_test: this line is on the log's surface, which the screen does "
	"not show once VT 1 is on it (#970)";
static const char vt_line[] =
	"gpu_test: this line is on VT 1, which the screen shows (#970)";

int
main(int argc, char **argv)
{
	mach_port_t			gpu = MACH_PORT_NULL;
	vm_offset_t			data = 0;
	mach_msg_type_number_t		cnt = 0;
	const struct gpu_device_info	*d;
	unsigned int			n = 0, i, passed = 0, waited;
	int				found = 0, rc;
	struct uros_cap			tok;
	kern_return_t			kr;
	char				buf[200];

	(void)argc;
	(void)argv;
	printf("gpu_test: started\n");

	/* [1] gpu_server checks "gpu" in only after its discovery. */
	rc = -1;
	for (waited = 0; waited <= WAIT_MS && rc != 0; waited += STEP_MS) {
		rc = gpu_console_init("gpu_test");
		if (rc != 0)
			(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
					    STEP_MS);
	}
	if (rc == 0 && netname_look_up(name_server_port, "", "gpu", &gpu) ==
	    KERN_SUCCESS) {
		printf("gpu_test: [1] libgpu_console found \"gpu\" and a "
		       "capability to write text, after %u ms\n", waited);
		passed++;
	} else {
		printf("gpu_test: [1] libgpu_console found no \"gpu\" to write "
		       "to within %u ms -- WRONG\n", WAIT_MS);
		printf("gpu_test: %u of %d arms passed\n", passed, ARMS);
		return 0;
	}

	/* [2] */
	kr = gpu_query_devices(gpu, &data, &cnt, &n);
	d = (const struct gpu_device_info *)data;
	if (kr == KERN_SUCCESS && n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; kr == KERN_SUCCESS && i < n && !found; i++)
		found = strncmp(d[i].module_name, "display",
				sizeof(d[i].module_name)) == 0 &&
			d[i].n_displays == 1;
	if (found) {
		printf("gpu_test: [2] gpu_server's device %u is its display "
		       "module's, with one display\n", d[i - 1].id);
		passed++;
	} else
		printf("gpu_test: [2] gpu_server names %u device(s) (0x%x), and "
		       "none is the display module's with a display -- WRONG\n",
		       n, kr);
	if (kr == KERN_SUCCESS && cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);

	/* [3] */
	memset(&tok, 0, sizeof(tok));
	kr = cap_request(GPU_CAP_RESOURCE_TYPE, 0, GPU_CAP_DISPLAY_SCANOUT, 0,
			 &tok);
	(void)snprintf(buf, sizeof(buf), "%s\n", log_line);
	gpu_console_puts_surface(0, buf, strlen(buf));
	(void)snprintf(buf, sizeof(buf), "%s\n", vt_line);
	gpu_console_puts_surface(1, buf, strlen(buf));
	gpu_console_set_active_surface(1);
	if (kr == KERN_SUCCESS)
		kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
	printf("%s\n", log_line);
	printf("%s\n", vt_line);
	if (kr == KERN_SUCCESS) {
		printf("gpu_test: [3] a line on the log's surface and one on VT "
		       "1's, the switch to VT 1, and text_sync answered: all of "
		       "it drawn\n");
		passed++;
	} else
		printf("gpu_test: [3] text_sync after the lines and the switch: "
		       "0x%x -- WRONG\n", kr);

	printf("gpu_test: %u of %d arms passed\n", passed, ARMS);
	return 0;
}
