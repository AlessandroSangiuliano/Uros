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
 *       line on the screen and must not read the log's;
 *   [4] the display's driver killed -- its task, found by its name with the
 *       master host port this line's -H gives -- the HAL starting it again,
 *       a second line on VT 1, and text_sync() answered: gpu_server opened a
 *       session on the new driver and drew VT 1 whole, so that the readback
 *       finds both of VT 1's lines on the screen, and not the line the new
 *       driver drew before gpu_server came back (#970);
 *   [5] a call with no token is refused: text_sync with an empty one, which
 *       every routine's check passed before #204;
 *   [6] a line printed once is on the log's surface once (#1103): printed,
 *       given ONCE_MS to be drawn, text_sync answered, then the log's surface
 *       on the screen and the line that says so, a moment after which
 *       scripts/fbcons-readback.py counts the rows once_line is on -- one, not
 *       two, and not none.  VT 1 is put back ONCE_SHOW_MS later, so that the
 *       screen ends as [3] and [4] left it;
 *   [7] a scroll and a switch made in the order asked (#1099): VT 3 on the
 *       screen and VT3_LINES lines sent to it in VT3_CHUNKS chunks, then at
 *       once a scroll back of SCROLL_ROWS and a switch to VT 2, asked while
 *       the worker draws the chunks; text_sync, VT 3 shown again and the line
 *       that says so, at which fbcons-readback.py --freeze finds VT 3
 *       scrolled back -- "vt3 row 25" on the screen, "vt3 row 80" off it.  A
 *       worker that made the switch first scrolled VT 2 and left VT 3 live.
 *       VT 1 put back after, as [6] does;
 *   [8] text_sync answers once what was sent before it is drawn (#1100):
 *       gpu_server's count of the chunks its worker took, asked before and
 *       after SYNC_CHUNKS chunks on VT 3, on the screen, and a text_sync --
 *       the count moved by SYNC_CHUNKS at least, or the answer came first.
 *
 * The last of gpu.conf, so that its last line ends the run.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/bootstrap.h>		/* bootstrap_ports(): [4] */
#include <mach/mach_interface.h>	/* urmach_task_get_name(): [4] */
#include <mach/mach_host.h>		/* processor_set_*(): [4] */
#include <mach/task_name.h>		/* URMACH_TASK_NAME_MAX */
#include <mach/thread_switch.h>		/* SWITCH_OPTION_WAIT */
#include <mach/gpu_stats.h>		/* [8]: struct gpu_stats */
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <stdio.h>
#include <string.h>

#include <libcap.h>			/* cap_request() */
#include <gpu_console.h>		/* libgpu_console */
#include "gpu_server.h"			/* MIG: gpu_server.defs's client half */
#include "hal.h"			/* MIG: the HAL's, for [4] */
#include "hal_server.h"			/* struct hal_device_info, HAL_DRIVER_* */
#include <gpu/gpu_types.h>		/* struct gpu_device_info, the cap's */

#define ARMS		8
#define ONCE_MS		1000	/* [6]: the drain's time to draw once_line */
#define ONCE_SHOW_MS	1000	/* [6]: the log's surface on the screen */
#define VT3_LINES	80	/* [7]: more than a screen, so that VT 3 has rows to go back to */
#define VT3_CHUNKS	3	/* [7]: with the scroll and the switch, a port queue's 5 */
#define SCROLL_ROWS	12	/* [7]: as Shift+PgUp scrolls, CONSOLE_SCROLL_STEP */
#define SYNC_CHUNKS	3	/* [8]: with text_sync, a port queue's 4 of 5 */
#define WAIT_MS		10000
#define STEP_MS		100

static const char log_line[] =
	"gpu_test: this line is on the log's surface, which the screen does "
	"not show once VT 1 is on it (#970)";
static const char vt_line[] =
	"gpu_test: this line is on VT 1, which the screen shows (#970)";
static const char again_line[] =
	"gpu_test: and this one too, written after the display's driver was "
	"killed and started again (#970)";
static const char once_line[] =
	"gpu_test: this line is printed once, and is on the log's surface "
	"once (#1103)";
/*
 * [7]: VT 3's fortieth row, long enough for fbcons-readback.py to look for
 * in the serial log, where it is said as well -- on the screen whether VT 3
 * is live or scrolled back, so that the readback has a row to compare.
 */
static const char vt3_row40[] =
	"gpu_test: [7] VT 3's fortieth row, said on the wire as well (#1099)";

/* [7]: VT 3's other rows, short, which the readback does not compare. */
static const char *
vt3_row(unsigned int row)
{
	static char	b[16];

	(void)snprintf(b, sizeof(b), "vt3 row %02u", row);
	return b;
}

/*
 * [4]: the task named `name' among those the master host port lists --
 * this line's -H gives it -- terminated.  NULL, or why not; as chora_test's
 * [10] kills a chora.
 */
static const char *
kill_by_name(const char *name)
{
	mach_port_t		host = MACH_PORT_NULL, dev = MACH_PORT_NULL;
	mach_port_t		wired = MACH_PORT_NULL, paged = MACH_PORT_NULL;
	mach_port_t		sec = MACH_PORT_NULL, pset_name = MACH_PORT_NULL;
	mach_port_t		pset = MACH_PORT_NULL, me = mach_task_self();
	task_port_array_t	tasks = 0;
	mach_msg_type_number_t	ntasks = 0, i;
	const char		*why = "no task of that name";
	kern_return_t		kr;

	kr = bootstrap_ports(bootstrap_port, &host, &dev, &wired, &paged, &sec);
	if (kr == KERN_SUCCESS)
		kr = processor_set_default(host, &pset_name);
	if (kr == KERN_SUCCESS &&
	    host_processor_set_priv(host, pset_name, &pset) != KERN_SUCCESS)
		return "the host port this line has is not the master host "
		       "port (no -H)";
	if (kr == KERN_SUCCESS)
		kr = processor_set_tasks(pset, &tasks, &ntasks);
	if (kr != KERN_SUCCESS)
		return "the tasks could not be listed";
	for (i = 0; i < ntasks; i++) {
		char			got[URMACH_TASK_NAME_MAX];
		mach_msg_type_number_t	cnt = sizeof got;

		memset(got, 0, sizeof got);
		if (why != NULL && tasks[i] != me &&
		    urmach_task_get_name(tasks[i], got, &cnt) == KERN_SUCCESS &&
		    strcmp(got, name) == 0)
			why = task_terminate(tasks[i]) == KERN_SUCCESS ? NULL
			      : "task_terminate() refused";
		(void)mach_port_deallocate(me, tasks[i]);
	}
	if (tasks != 0)
		(void)vm_deallocate(me, (vm_address_t)tasks,
				    ntasks * sizeof(*tasks));
	if (MACH_PORT_VALID(pset))
		(void)mach_port_deallocate(me, pset);
	if (MACH_PORT_VALID(pset_name))
		(void)mach_port_deallocate(me, pset_name);
	return why;
}

/* [4]: the display device the HAL lists first, by its address; 0 for none. */
static int
display_of(mach_port_t hal, struct hal_device_info *out)
{
	vm_offset_t		data = 0;
	mach_msg_type_number_t	cnt = 0;
	const struct hal_device_info *d;
	unsigned int		i, n = 0;
	int			found = 0;

	if (hal_list_devices(hal, &data, &cnt, &n) != KERN_SUCCESS)
		return 0;
	d = (const struct hal_device_info *)data;
	if (n > cnt / sizeof(*d))
		n = cnt / sizeof(*d);
	for (i = 0; i < n && !found; i++)
		if ((d[i].class_rev >> 24) == PCI_CLASS_DISPLAY) {
			*out = d[i];
			found = 1;
		}
	if (cnt != 0)
		(void)vm_deallocate(mach_task_self(), data, cnt);
	return found;
}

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
		printf("gpu_test: %u of %d arms passed%s\n", passed, ARMS,
		       passed == ARMS ? "" : " -- WRONG");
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

	/* [4] */
	{
		mach_port_t		hal = MACH_PORT_NULL, ctl = MACH_PORT_NULL;
		struct hal_device_info	dev;
		char			name[URMACH_TASK_NAME_MAX];
		mach_msg_type_number_t	len = sizeof(name);
		const char		*why = NULL;
		int			state = 0, starts = 0, before = 0;

		memset(name, 0, sizeof(name));
		memset(&dev, 0, sizeof(dev));
		if (netname_look_up(name_server_port, "", "hal", &hal) !=
		    KERN_SUCCESS || !display_of(hal, &dev))
			why = "the HAL named no display device";
		else if (hal_get_device_driver(hal, dev.bus, dev.slot, dev.func,
					       name, &len) != KERN_SUCCESS ||
			 hal_get_driver_state(hal, dev.bus, dev.slot, dev.func,
					      &state, &before) != KERN_SUCCESS)
			why = "the HAL did not say the display's driver";
		else
			why = kill_by_name(name);
		/* the HAL's second start, and the new driver's port */
		for (waited = 0; why == NULL && waited <= WAIT_MS;
		     waited += STEP_MS) {
			(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
					    STEP_MS);
			if (hal_get_driver_state(hal, dev.bus, dev.slot,
						 dev.func, &state, &starts) ==
			    KERN_SUCCESS && state == HAL_DRIVER_RUNNING &&
			    starts == before + 1 &&
			    netname_look_up(name_server_port, "", name, &ctl) ==
			    KERN_SUCCESS) {
				(void)mach_port_deallocate(mach_task_self(),
							   ctl);
				break;
			}
		}
		if (why == NULL && waited > WAIT_MS)
			why = "the HAL did not start the driver again";
		if (why == NULL) {
			(void)snprintf(buf, sizeof(buf), "%s\n", again_line);
			gpu_console_puts_surface(1, buf, strlen(buf));
			kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
			printf("%s\n", again_line);
		}
		if (why == NULL && kr == KERN_SUCCESS) {
			printf("gpu_test: [4] %s killed, started again by the HAL "
			       "(start %d) within %u ms, a second line on VT 1, "
			       "and text_sync answered\n", name, starts, waited);
			passed++;
		} else
			printf("gpu_test: [4] %s: %s, text_sync 0x%x -- WRONG\n",
			       name[0] ? name : "the display's driver",
			       why != NULL ? why : "killed and started again",
			       kr);
	}

	/*
	 * [5] #204.  ⚠️ Not the name of the refusal in the line that passes:
	 * the harness takes its FAIL for a failure.
	 */
	{
		char none = 0;

		kr = gpu_text_sync(gpu, &none, 0);
		if (kr == KERN_PROTECTION_FAILURE) {
			printf("gpu_test: [5] text_sync with no token: refused, "
			       "0x%x, as asked (#204)\n", kr);
			passed++;
		} else
			printf("gpu_test: [5] text_sync with no token: 0x%x, where "
			       "the refusal 0x%x was asked -- WRONG\n", kr,
			       KERN_PROTECTION_FAILURE);
	}

	/*
	 * [6] #1103.  Its printf goes to the console, and on x86-64 every line
	 * of the console is in the kernel's log ring, which bootstrap drains
	 * onto the log's surface: one road.  The judge is the screen, read by
	 * fbcons-readback.py --once at the line that says the log's surface is
	 * on it; this arm says only that the calls were answered.
	 */
	printf("%s\n", once_line);
	(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ONCE_MS);
	kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
	gpu_console_set_active_surface(0);
	if (kr == KERN_SUCCESS)
		kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
	if (kr == KERN_SUCCESS) {
		printf("gpu_test: [6] a line printed once, given %u ms to be "
		       "drawn, and the log's surface on the screen: text_sync "
		       "answered (#1103)\n", ONCE_MS);
		passed++;
	} else
		printf("gpu_test: [6] text_sync after the line printed once and "
		       "the switch to the log's surface: 0x%x -- WRONG\n", kr);
	(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, ONCE_SHOW_MS);
	gpu_console_set_active_surface(1);
	(void)gpu_text_sync(gpu, (char *)&tok, sizeof(tok));

	/*
	 * [7] #1099.  The chunks, the scroll and the switch go out at once, as
	 * many messages as gpu_server's port holds, so that the two are asked
	 * while the worker still has chunks to draw.  The judge is the screen;
	 * this arm says only that text_sync answered.
	 */
	{
		char		big[1024];
		unsigned int	row = 0, c, k, per;
		size_t		used;

		printf("gpu_test: [7] VT 3 gets %u lines, \"vt3 row 01\" to "
		       "\"vt3 row %02u\", then a scroll back of %u rows and a "
		       "switch to VT 2 (#1099)\n", VT3_LINES, VT3_LINES,
		       SCROLL_ROWS);
		printf("%s\n", vt3_row40);
		gpu_console_set_active_surface(3);
		kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
		for (c = 0; c < VT3_CHUNKS; c++) {
			per = VT3_LINES / VT3_CHUNKS +
			      (c < VT3_LINES % VT3_CHUNKS ? 1 : 0);
			for (used = 0, k = 0; k < per; k++)
				used += (size_t)snprintf(big + used,
							 sizeof(big) - used,
							 "%s\n", ++row == 40 ?
							 vt3_row40 :
							 vt3_row(row));
			gpu_console_puts_surface(3, big, used);
		}
		gpu_console_scroll(SCROLL_ROWS);
		gpu_console_set_active_surface(2);
		if (kr == KERN_SUCCESS)
			kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
		gpu_console_set_active_surface(3);
		if (kr == KERN_SUCCESS)
			kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
		if (kr == KERN_SUCCESS) {
			printf("gpu_test: [7] VT 3's lines, a scroll back and a "
			       "switch to VT 2 asked while they were drawn, and "
			       "VT 3 on the screen again: text_sync answered "
			       "(#1099)\n");
			passed++;
		} else
			printf("gpu_test: [7] text_sync after VT 3's lines, the "
			       "scroll and the switches: 0x%x -- WRONG\n", kr);
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
				    ONCE_SHOW_MS);
		gpu_console_set_active_surface(1);
		(void)gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
	}

	/*
	 * [8] #1100.  Each chunk scrolls the surface on the screen, so that the
	 * worker draws every row for each: a few milliseconds of its time,
	 * where the chunks, text_sync and query_stats are a few microseconds of
	 * the dispatch thread's.  A text_sync answered at once is back with the
	 * worker on its first chunk, and the count short.  query_stats wants a
	 * DEV_ADMIN token.
	 */
	{
		struct uros_cap		adm;
		struct gpu_stats	st;
		char			blob[GPU_STATS_BLOB_MAX];
		mach_msg_type_number_t	bl;
		unsigned long long	before = 0, after = 0;
		char			big[1024];
		size_t			used;
		unsigned int		c, k;

		memset(&adm, 0, sizeof(adm));
		kr = cap_request(GPU_CAP_RESOURCE_TYPE, 0, GPU_CAP_DEV_ADMIN, 0,
				 &adm);
		gpu_console_set_active_surface(3);
		if (kr == KERN_SUCCESS)
			kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
		bl = sizeof(blob);
		if (kr == KERN_SUCCESS)
			kr = gpu_query_stats(gpu, (char *)&adm, sizeof(adm),
					     blob, &bl);
		if (kr == KERN_SUCCESS && bl >= sizeof(st)) {
			memcpy(&st, blob, sizeof(st));
			before = st.text_render_chunks_processed;
		}
		for (c = 0; kr == KERN_SUCCESS && c < SYNC_CHUNKS; c++) {
			for (used = 0, k = 0; k < 30; k++)
				used += (size_t)snprintf(big + used,
							 sizeof(big) - used,
							 "vt3 sync %u.%02u\n",
							 c, k);
			gpu_console_puts_surface(3, big, used);
		}
		if (kr == KERN_SUCCESS)
			kr = gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
		bl = sizeof(blob);
		if (kr == KERN_SUCCESS)
			kr = gpu_query_stats(gpu, (char *)&adm, sizeof(adm),
					     blob, &bl);
		if (kr == KERN_SUCCESS && bl >= sizeof(st)) {
			memcpy(&st, blob, sizeof(st));
			after = st.text_render_chunks_processed;
		}
		if (kr == KERN_SUCCESS && after - before >= SYNC_CHUNKS) {
			printf("gpu_test: [8] %u chunks on VT 3, on the screen, "
			       "and text_sync answered once gpu_server's worker "
			       "had taken them: its count moved by %llu "
			       "(#1100)\n", SYNC_CHUNKS, after - before);
			passed++;
		} else
			printf("gpu_test: [8] %u chunks on VT 3 and text_sync: "
			       "gpu_server's count of chunks taken moved by %llu, "
			       "0x%x -- WRONG\n", SYNC_CHUNKS, after - before, kr);
		gpu_console_set_active_surface(1);
		(void)gpu_text_sync(gpu, (char *)&tok, sizeof(tok));
	}

	printf("gpu_test: %u of %d arms passed%s\n", passed, ARMS,
	       passed == ARMS ? "" : " -- WRONG");
	return 0;
}
