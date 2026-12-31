/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * gpu_test -- gpu_server on x86-64, the control plane above the display's
 * module, as a client of libgpu_console sees it (#499, #970).
 *
 *   [1] gpu_console_init() finds "gpu" -- a capability to write text is asked
 *       for when a surface is first written (#204);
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
 *   [5] a call with no token is refused: text_sync and device_open with an
 *       empty one, which every routine's check passed before #204;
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
 *       gpu_server's count of the chunks its worker has drawn, asked before
 *       and after SYNC_CHUNKS chunks on VT 3, on the screen, and a text_sync --
 *       the count moved by SYNC_CHUNKS at least, or the answer came first --
 *       and after each of SYNC_ALONE more, one at a time, whose text_sync goes
 *       out once the worker has taken it, with nothing queued behind (#1125);
 *   [9] a capability its manifest does not grant -- VT 2's surface, which
 *       this test only shows -- is refused by cap_server (#204): RESOURCE_GPU
 *       is a type it models, where the tag 'GPU\0' was issued to anyone;
 *  [10] a token for VT 1 writes VT 1 and nothing else (#204): with it a handle
 *       on the log's surface and one on the display are refused, VT 1's handle
 *       is refused the switch and the scroll, and the routines that carry the
 *       token refuse it the log's surface and the switch -- two refusals of
 *       each in gpu_server's count, a simpleroutine having no reply to say one
 *       in -- while it still writes VT 1 and text_sync takes it;
 *  [11] a handle whose token is revoked writes no more (#204): a line through
 *       a handle on VT 3, the token revoked, and the next line and a sync
 *       refused -- the handle asks the token again on cap_server's notice, or
 *       at a call the kernel's revocation epoch having moved;
 *  [12] a handle ends with its last send right (#204): gpu_server's count of
 *       handles, down by one once a handle's send right is let go.
 *
 * #204: the text, the switches, the scrolls and the syncs go to handles
 * (libgpu_console), each opened once with a capability for its resource, by
 * the ids of gpu/gpu_types.h; the manifest, gpu_test.manifest, grants those.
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

#define ARMS		12
#define ONCE_MS		1000	/* [6]: the drain's time to draw once_line */
#define ONCE_SHOW_MS	1000	/* [6]: the log's surface on the screen */
#define VT3_LINES	80	/* [7]: more than a screen, so that VT 3 has rows to go back to */
#define VT3_CHUNKS	3	/* [7]: with the scroll and the switch, a port queue's 5 */
#define SCROLL_ROWS	12	/* [7]: as Shift+PgUp scrolls, CONSOLE_SCROLL_STEP */
#define SYNC_CHUNKS	3	/* [8]: with text_sync, a port queue's 4 of 5 */
#define SYNC_ALONE	10	/* [8]: and as many by themselves (#1125) */
#define SYNC_LOOKS	20000	/* [8]: for one to be taken, a few us each */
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

/* #204: device 1's handle, on which gpu_server's counters are read. */
static mach_port_t	adm = MACH_PORT_NULL;

/* #204: a token for `resource' and `ops', as the manifest grants or not. */
static kern_return_t
token_for(uint64_t resource, uint64_t ops, struct uros_cap *tok)
{
	memset(tok, 0, sizeof(*tok));
	return cap_request(RESOURCE_GPU, resource, ops, 0, tok);
}

/* #204: a handle on `resource' for `ops', opened with `tok'. */
static kern_return_t
handle_with(mach_port_t gpu, const struct uros_cap *tok, uint64_t resource,
	    uint64_t ops, mach_port_t *h)
{
	*h = MACH_PORT_NULL;
	return gpu_handle_open(gpu, (char *)tok, sizeof(*tok), resource, ops, h);
}

/* #204: a handle the arm should not have been given, given back. */
static void
let_go(mach_port_t *h)
{
	if (MACH_PORT_VALID(*h))
		(void)mach_port_deallocate(mach_task_self(), *h);
	*h = MACH_PORT_NULL;
}

/* [8]: thirty lines for VT 3, which scroll it; how many bytes they are. */
static size_t
thirty_lines(char *big, size_t size, const char *what, unsigned int c)
{
	size_t		used = 0;
	unsigned int	k;

	for (k = 0; k < 30; k++)
		used += (size_t)snprintf(big + used, size - used,
					 "vt3 %s %u.%02u\n", what, c, k);
	return used;
}

/* gpu_server's counters, on device 1's handle; 0 when read. */
static int
stats_now(struct gpu_stats *st)
{
	char			blob[GPU_STATS_BLOB_MAX];
	mach_msg_type_number_t	bl = sizeof(blob);

	if (adm == MACH_PORT_NULL ||
	    gpu_handle_query_stats(adm, blob, &bl) != KERN_SUCCESS ||
	    bl < sizeof(*st))
		return -1;
	memcpy(st, blob, sizeof(*st));
	return 0;
}

#define VT(n)		GPU_RES_SURFACE(GPU_TEXT_DEV, GPU_TEXT_DISP, n)
#define DISPLAY		GPU_RES_DISPLAY(GPU_TEXT_DEV, GPU_TEXT_DISP)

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
	mach_port_t			h = MACH_PORT_NULL;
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
		printf("gpu_test: [1] libgpu_console found \"gpu\", after %u ms "
		       "-- a capability is asked for at the first line (#204)\n",
		       waited);
		passed++;
	} else {
		printf("gpu_test: [1] libgpu_console found no \"gpu\" to write "
		       "to within %u ms -- WRONG\n", WAIT_MS);
		printf("gpu_test: %u of %d arms passed%s\n", passed, ARMS,
		       passed == ARMS ? "" : " -- WRONG");
		return 0;
	}

	/* #204: device 1's handle, for the counters [8] and [10]-[12] read. */
	if (token_for(GPU_RES_DEVICE(GPU_TEXT_DEV), GPU_CAP_DEV_ADMIN, &tok) !=
	    KERN_SUCCESS ||
	    handle_with(gpu, &tok, GPU_RES_DEVICE(GPU_TEXT_DEV),
			GPU_CAP_DEV_ADMIN, &adm) != KERN_SUCCESS)
		adm = MACH_PORT_NULL;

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
	(void)snprintf(buf, sizeof(buf), "%s\n", log_line);
	gpu_console_puts_surface(0, buf, strlen(buf));
	(void)snprintf(buf, sizeof(buf), "%s\n", vt_line);
	gpu_console_puts_surface(1, buf, strlen(buf));
	gpu_console_set_active_surface(1);
	kr = gpu_console_sync();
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
			kr = gpu_console_sync();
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
	 * the harness takes its FAIL for a failure.  Two routines, as the
	 * refusal is in two checks: text_sync's, which reads the resource from
	 * the token, and device_open's, which names its device.
	 */
	{
		char		none = 0;
		kern_return_t	ko;

		kr = gpu_text_sync(gpu, &none, 0);
		ko = gpu_device_open(gpu, &none, 0, GPU_TEXT_DEV);
		if (kr == KERN_PROTECTION_FAILURE &&
		    ko == KERN_PROTECTION_FAILURE) {
			printf("gpu_test: [5] text_sync and device_open with no "
			       "token: refused, 0x%x and 0x%x, as asked (#204)\n",
			       kr, ko);
			passed++;
		} else
			printf("gpu_test: [5] with no token, text_sync 0x%x and "
			       "device_open 0x%x, where the refusal 0x%x was asked "
			       "of both -- WRONG\n", kr, ko,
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
	kr = gpu_console_sync();
	gpu_console_set_active_surface(0);
	if (kr == KERN_SUCCESS)
		kr = gpu_console_sync();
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
	(void)gpu_console_sync();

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
		kr = gpu_console_sync();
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
			kr = gpu_console_sync();
		gpu_console_set_active_surface(3);
		if (kr == KERN_SUCCESS)
			kr = gpu_console_sync();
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
		(void)gpu_console_sync();
	}

	/*
	 * [8] #1100.  Each chunk scrolls the surface on the screen, so that the
	 * worker draws every row for each: a few milliseconds of its time,
	 * where the chunks, text_sync and query_stats are a few microseconds of
	 * the dispatch thread's.  A text_sync answered at once is back with the
	 * worker on its first chunk, and the count short.  The counters are read
	 * on device 1's handle, opened for GPU_CAP_DEV_ADMIN (#204).
	 *
	 * Then a chunk alone, and its text_sync once the worker has taken it:
	 * with nothing queued and the chunk half drawn, who waits for the queue
	 * to be empty and no more answers there (#1125).  A chunk that was
	 * drawn before this task could ask, as at one processor every one is,
	 * asks nothing.
	 */
	{
		struct gpu_stats	st;
		unsigned long long	before = 0, after = 0, was;
		char			big[1024];
		unsigned int		c, k, in_hand = 0, early = 0;

		gpu_console_set_active_surface(3);
		kr = gpu_console_sync();
		if (kr == KERN_SUCCESS && stats_now(&st) != 0)
			kr = KERN_FAILURE;	/* no admin handle (#204) */
		if (kr == KERN_SUCCESS)
			before = st.text_render_chunks_processed;
		for (c = 0; kr == KERN_SUCCESS && c < SYNC_CHUNKS; c++) {
			gpu_console_puts_surface(3, big,
						 thirty_lines(big, sizeof(big),
							      "sync", c));
		}
		if (kr == KERN_SUCCESS)
			kr = gpu_console_sync();
		if (kr == KERN_SUCCESS && stats_now(&st) != 0)
			kr = KERN_FAILURE;
		if (kr == KERN_SUCCESS)
			after = st.text_render_chunks_processed;
		for (c = 0; kr == KERN_SUCCESS && c < SYNC_ALONE; c++) {
			was = st.text_render_chunks_processed;
			gpu_console_puts_surface(3, big,
						 thirty_lines(big, sizeof(big),
							      "alone", c));
			for (k = 0; k < SYNC_LOOKS && kr == KERN_SUCCESS &&
			     st.text_render_chunks_taken == was; k++)
				if (stats_now(&st) != 0)
					kr = KERN_FAILURE;
			if (st.text_render_chunks_taken == was + 1 &&
			    st.text_render_chunks_processed == was)
				in_hand++;
			if (kr == KERN_SUCCESS)
				kr = gpu_console_sync();
			if (kr == KERN_SUCCESS && stats_now(&st) != 0)
				kr = KERN_FAILURE;
			if (kr == KERN_SUCCESS &&
			    st.text_render_chunks_processed == was)
				early++;
		}
		if (kr == KERN_SUCCESS && after - before >= SYNC_CHUNKS &&
		    early == 0) {
			printf("gpu_test: [8] %u chunks on VT 3, on the screen, "
			       "and text_sync answered once gpu_server's worker "
			       "had drawn them: its count moved by %llu "
			       "(#1100)\n", SYNC_CHUNKS, after - before);
			if (in_hand != 0)
				printf("gpu_test: [8] and once it had drawn "
				       "one sent alone, %u times of %u asked "
				       "while it was drawing it (#1125)\n",
				       in_hand, SYNC_ALONE);
			else
				printf("gpu_test: [8] NOT ASKED while the "
				       "worker was drawing a chunk sent "
				       "alone: each of %u was drawn before "
				       "this task could ask\n", SYNC_ALONE);
			passed++;
		} else {
			if (kr != KERN_SUCCESS || after - before < SYNC_CHUNKS)
				printf("gpu_test: [8] %u chunks on VT 3 and "
				       "text_sync: gpu_server's count of "
				       "chunks drawn moved by %llu, 0x%x -- "
				       "WRONG\n", SYNC_CHUNKS, after - before,
				       kr);
			if (early != 0)
				printf("gpu_test: [8] text_sync answered "
				       "before the one chunk sent before it "
				       "was drawn, %u times of %u, %u of them "
				       "asked while gpu_server's worker was "
				       "drawing it -- WRONG\n", early,
				       SYNC_ALONE, in_hand);
		}
		gpu_console_set_active_surface(1);
		(void)gpu_console_sync();
	}

	/*
	 * [9] #204.  VT 2's surface: shown by [7], written by nobody here, and
	 * so not in gpu_test.manifest.  cap_server asks the manifest of every
	 * type it models, and RESOURCE_GPU is one -- the tag 'GPU\0' before it
	 * was above them, and issued to anyone.
	 */
	kr = token_for(VT(2), GPU_CAP_SURFACE_WRITE, &tok);
	if (kr == CAP_ERR_NOT_IN_MANIFEST) {
		printf("gpu_test: [9] a capability to write VT 2, which its "
		       "manifest does not grant: refused by cap_server, %d, as "
		       "asked (#204)\n", kr);
		passed++;
	} else
		printf("gpu_test: [9] a capability to write VT 2, which its "
		       "manifest does not grant: %d, where cap_server's refusal "
		       "%d was asked -- WRONG\n", kr, CAP_ERR_NOT_IN_MANIFEST);

	/*
	 * [10] #204.  A token for VT 1 alone.  Refused, and counted apart: a
	 * handle on the log's surface and one on the display opened with it;
	 * the switch and the scroll asked on VT 1's handle; text_puts_on to the
	 * log's surface and text_set_active carrying it -- two of each, in
	 * gpu_server's count of refusals, as a simpleroutine has no reply to
	 * say one in.  Taken: a line on VT 1 through its handle, and text_sync
	 * carrying the token.  Each check asked resource 0 before, so that a
	 * token for any surface did all of it.  The switch and the scroll ask
	 * for VT 1 and nothing, so that the screen stays as [8] left it if one
	 * were made.
	 */
	{
		struct uros_cap		t1;
		struct gpu_stats	a, b, c, d;
		mach_port_t		h1 = MACH_PORT_NULL, h0 = MACH_PORT_NULL;
		mach_port_t		hd = MACH_PORT_NULL;
		kern_return_t		open0 = KERN_SUCCESS, opend = KERN_SUCCESS;
		kern_return_t		sync1 = KERN_FAILURE;
		unsigned long long	opens = 0, on_handle = 0, with_token = 0;
		unsigned long long	chunks = 0;
		const char		*why = NULL;

		memset(&a, 0, sizeof(a));
		memset(&b, 0, sizeof(b));
		memset(&c, 0, sizeof(c));
		memset(&d, 0, sizeof(d));
		kr = token_for(VT(1), GPU_CAP_SURFACE_WRITE, &t1);
		if (kr == KERN_SUCCESS)
			kr = handle_with(gpu, &t1, VT(1), GPU_CAP_SURFACE_WRITE,
					 &h1);
		if (kr != KERN_SUCCESS)
			why = "VT 1's token or handle was not given";
		else if (gpu_console_sync() != KERN_SUCCESS || stats_now(&a) != 0)
			why = "gpu_server's counters could not be read";
		if (why == NULL) {
			open0 = handle_with(gpu, &t1, VT(0),
					    GPU_CAP_SURFACE_WRITE, &h0);
			opend = handle_with(gpu, &t1, DISPLAY,
					    GPU_CAP_DISPLAY_SCANOUT, &hd);
			if (stats_now(&b) != 0)
				why = "gpu_server's counters could not be read";
		}
		if (why == NULL) {
			(void)gpu_handle_set_active(h1, 1);
			(void)gpu_handle_scroll(h1, 0);
			if (gpu_handle_sync(h1) != KERN_SUCCESS ||
			    stats_now(&c) != 0)
				why = "VT 1's handle did not sync, or the counters "
				      "could not be read";
		}
		if (why == NULL) {
			(void)snprintf(buf, sizeof(buf), "gpu_test: [10] not on "
				       "the log's surface: VT 1's token\n");
			(void)gpu_text_puts_on(gpu, (char *)&t1, sizeof(t1), 0,
					       buf, strlen(buf));
			(void)gpu_text_set_active(gpu, (char *)&t1, sizeof(t1),
						  1);
			(void)snprintf(buf, sizeof(buf), "gpu_test: [10] on VT 1, "
				       "through its handle (#204)\n");
			(void)gpu_handle_puts(h1, buf, strlen(buf));
			sync1 = gpu_text_sync(gpu, (char *)&t1, sizeof(t1));
			/*
			 * On the wire as well, as [3]'s and [4]'s lines on VT 1 are:
			 * the screen ends on VT 1, and scripts/fbcons-readback.py
			 * asks every row it reads there of the serial log.
			 */
			printf("%s", buf);
			if (stats_now(&d) != 0)
				why = "gpu_server's counters could not be read";
		}
		opens = b.calls_refused - a.calls_refused;
		on_handle = c.calls_refused - b.calls_refused;
		with_token = d.calls_refused - c.calls_refused;
		chunks = d.text_render_chunks_processed -
			 c.text_render_chunks_processed;
		if (why == NULL && open0 == KERN_PROTECTION_FAILURE &&
		    opend == KERN_PROTECTION_FAILURE && opens == 2 &&
		    on_handle == 2 && with_token == 2 && sync1 == KERN_SUCCESS &&
		    chunks >= 1) {
			printf("gpu_test: [10] VT 1's token: refused the log's "
			       "surface and the display -- 2 opens, 2 calls on VT "
			       "1's handle, 2 calls carrying it -- and VT 1 written "
			       "and text_sync taken (#204)\n");
			passed++;
		} else
			printf("gpu_test: [10] VT 1's token: %s; refusals counted: "
			       "%llu of the 2 opens (the log's surface 0x%x, the "
			       "display 0x%x), %llu of the 2 calls on VT 1's "
			       "handle, %llu of the 2 calls carrying the token; "
			       "text_sync 0x%x, chunks drawn %llu -- WRONG\n",
			       why != NULL ? why : "asked", opens, open0, opend,
			       on_handle, with_token, sync1, chunks);
		let_go(&h0);
		let_go(&hd);
		let_go(&h1);
	}

	/*
	 * [11] #204.  A token of its own for VT 3, a handle opened with it and a
	 * line through it, answered; the token revoked, and the next line and a
	 * sync on the handle refused -- two in the count.  The handle asks the
	 * token again on cap_server's notice, or at a call, the kernel's epoch
	 * having moved, whichever comes first.
	 */
	{
		struct uros_cap		t3;
		struct gpu_stats	a, b;
		mach_port_t		h3 = MACH_PORT_NULL;
		kern_return_t		before = KERN_FAILURE, after = KERN_SUCCESS;
		kern_return_t		rk = KERN_FAILURE;
		unsigned long long	refused = 0;
		const char		*why = NULL;

		memset(&a, 0, sizeof(a));
		memset(&b, 0, sizeof(b));
		kr = token_for(VT(3), GPU_CAP_SURFACE_WRITE, &t3);
		if (kr == KERN_SUCCESS)
			kr = handle_with(gpu, &t3, VT(3), GPU_CAP_SURFACE_WRITE,
					 &h3);
		if (kr != KERN_SUCCESS)
			why = "VT 3's token or handle was not given";
		if (why == NULL) {
			(void)snprintf(buf, sizeof(buf), "gpu_test: [11] VT 3, "
				       "before its token is revoked\n");
			(void)gpu_handle_puts(h3, buf, strlen(buf));
			before = gpu_handle_sync(h3);
			printf("%s", buf);	/* on the wire as well, as [10]'s */
			if (stats_now(&a) != 0)
				why = "gpu_server's counters could not be read";
		}
		if (why == NULL) {
			rk = cap_revoke(t3.cap_id);
			(void)snprintf(buf, sizeof(buf), "gpu_test: [11] VT 3, "
				       "after -- not drawn\n");
			(void)gpu_handle_puts(h3, buf, strlen(buf));
			after = gpu_handle_sync(h3);
			if (gpu_console_sync() != KERN_SUCCESS || stats_now(&b) != 0)
				why = "gpu_server's counters could not be read "
				      "after";
		}
		refused = b.calls_refused - a.calls_refused;
		if (why == NULL && before == KERN_SUCCESS && rk == KERN_SUCCESS &&
		    after == KERN_PROTECTION_FAILURE && refused == 2) {
			printf("gpu_test: [11] a handle on VT 3 wrote, its token was "
			       "revoked, and its next line and sync were refused, "
			       "%llu refusals counted (#204)\n", refused);
			passed++;
		} else
			printf("gpu_test: [11] a handle on VT 3: %s; sync before the "
			       "revocation 0x%x, the revocation 0x%x, sync after "
			       "0x%x where 0x%x was asked; %llu refusals counted, "
			       "where 2 were -- WRONG\n",
			       why != NULL ? why : "asked", before, rk, after,
			       KERN_PROTECTION_FAILURE, refused);
		let_go(&h3);
	}

	/*
	 * [12] #204.  gpu_server's count of handles with one more opened on VT
	 * 3, and again once its send right is let go: the kernel says the last
	 * one went on the handle's port, ahead of the sync sent after, and
	 * gpu_server ends the handle.
	 */
	{
		struct uros_cap		t3;
		struct gpu_stats	a, b;
		const char		*why = NULL;

		memset(&a, 0, sizeof(a));
		memset(&b, 0, sizeof(b));
		h = MACH_PORT_NULL;
		if (token_for(VT(3), GPU_CAP_SURFACE_WRITE, &t3) != KERN_SUCCESS ||
		    handle_with(gpu, &t3, VT(3), GPU_CAP_SURFACE_WRITE, &h) !=
		    KERN_SUCCESS)
			why = "VT 3's token or handle was not given";
		else if (gpu_console_sync() != KERN_SUCCESS || stats_now(&a) != 0)
			why = "gpu_server's counters could not be read";
		if (why == NULL) {
			let_go(&h);
			if (gpu_console_sync() != KERN_SUCCESS ||
			    stats_now(&b) != 0)
				why = "gpu_server's counters could not be read "
				      "after";
		}
		if (why == NULL && a.handles_open == b.handles_open + 1) {
			printf("gpu_test: [12] a handle on VT 3, its send right let "
			       "go: gpu_server's handles %llu, then %llu (#204)\n",
			       (unsigned long long)a.handles_open,
			       (unsigned long long)b.handles_open);
			passed++;
		} else
			printf("gpu_test: [12] a handle on VT 3 let go: %s; "
			       "gpu_server's handles %llu, then %llu, where one "
			       "fewer was asked -- WRONG\n",
			       why != NULL ? why : "asked",
			       (unsigned long long)a.handles_open,
			       (unsigned long long)b.handles_open);
		let_go(&h);
	}

	printf("gpu_test: %u of %d arms passed%s\n", passed, ARMS,
	       passed == ARMS ? "" : " -- WRONG");
	return 0;
}
