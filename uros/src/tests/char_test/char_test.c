/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * One character out and one character in, through char_server (#497).
 *
 * ── What this is for ──
 *
 * #497's second clause asks for a character each way "demonstrated rather
 * than assumed", and until this file there was nothing on x86-64 to ask with:
 * char_server publishes "char" and nobody looks it up.  The server starting
 * is not the claim.  A driver that attaches, reports a chip and moves no byte
 * is exactly the shape of a stub with a plausible return.
 *
 * So this goes the whole way: name server, cap_server, the device list,
 * the cap-checked open, and then the two directions through the MIG surface
 * a real client would use -- char_tty_write and char_tty_read.
 *
 * ── The third word, and why this test needs it (#563) ──
 *
 * 🔴 THE INPUT HALF DEPENDS ON SOMEBODY TYPING.  An unattended boot has no
 * operator and the harness may or may not send a byte, so "no character
 * arrived" is not a failure -- it is the question never having been put.  A
 * test that called that WRONG would fail every ordinary boot, and would teach
 * its reader to stop reading it, which is what #451 and #563 are both about.
 *
 * Hence three outcomes, and the input arm names them:
 *
 *	PASS		a byte was typed and came back through char_server
 *	NOT ASKED	nothing was typed; the path was never exercised
 *	WRONG		a byte was typed and what came back was not it
 *
 * ⚠️ And the OUTPUT arm has no third word, deliberately.  Nothing outside
 * this task is needed for it: the write either reached the wire or it did
 * not, so declining is not available to it and offering the word would only
 * give a failure somewhere to hide.
 *
 * ── What this test does NOT show ──
 *
 * ⚠️ That IRQ 4 is delivered.  uart.so drains the chip from its read path as
 * well (#382, defence against a lost edge), so a byte reaches this test
 * identically whether the interrupt arrived or the peek rescued it.  The
 * module counts the two apart and says which carried the first byte; that
 * line, and not this test, is the evidence about the interrupt.
 *
 * ⚠️ That COM1 is char_server's alone.  It is not -- the kernel writes it too,
 * and on this target reads it for the debugger door.  That is #497's third
 * clause and this file has nothing to say about it.
 */

#include <mach.h>
#include <mach/mach_traps.h>
#include <mach/message.h>
#include <mach/port.h>
#include <mach/thread_switch.h>
#include <sys/timers.h>		/* #1009: getclock(), the arms' waits */

#include <stdio.h>
#include <string.h>

#include <servers/netname.h>
#include <servers/netname_defs.h>

#include <mach/cap_types.h>
#include "libcap.h"

#include "char_server.h"		/* MIG: char_* client stubs */
#include "device_master.h"		/* MIG: device_io_port_write (#497) */
#include <char/char_types.h>
#include <mach/bootstrap.h>

extern mach_port_t	name_server_port;
extern mach_port_t	bootstrap_port;
extern void		printf_init(mach_port_t device_server_port);

/*
 * Arm [4]'s writes, and how its fourth line ends: run-x86_64.sh asks for the
 * end, so the two are changed together (#1009).
 */
#define ARM4_WRITES	4
#define ARM4_END	"-- the end of the 16384 bytes (#1009)"

/*
 * The two scratch registers arm [3] pokes at (#497).
 *
 * 🔑 SCRATCH, so the arm costs nothing if it is WRONGLY ALLOWED.  Register 7
 * of a 16550 holds whatever was last written to it and does nothing else, so
 * a write that gets through changes no line setting, drops no byte and does
 * not disturb a driver mid-sentence.  An arm that proves a refusal has to be
 * willing to succeed, and this one can afford to.
 *
 * ⚠️ COM2 is here to keep the answer about COM1 meaningful.  A check that
 * refused every legacy port would pass the first half and would have taken
 * the kernel's own PIT and 8042 with it -- the very thing device_master.c
 * says it will not do.  Whether a COM2 exists on this board is not the
 * question: the kernel performs the `out' either way, and what is being read
 * here is the PERMISSION, not the chip.
 */
#define	COM1_SCRATCH	0x3FFu
#define	COM2_SCRATCH	0x2FFu

/*
 * How long the input arm waits.  char_tty_read does not block -- it returns
 * whatever the module's ring holds, which is nothing until a byte arrives --
 * so the wait is a poll, a try every 50 ms, for two seconds of the clock: long
 * enough for a harness that types after the banner, short enough that an
 * unattended boot is not held up by an arm that is going to decline.  #1009:
 * it was forty tries, "about two seconds", and since 963ca2cc a wait of 50 ms
 * lasts 60.
 */
#define	RX_TOTAL_MS	2000
#define	RX_WAIT_MS	50

/* #1009: the milliseconds since t0, or -1 when the clock is refused. */
static long
ms_since(const struct timespec *t0)
{
	struct timespec	t;

	if (getclock(TIMEOFDAY, &t) != 0)
		return -1;
	return (long)(t.tv_sec - t0->tv_sec) * 1000 +
	       (t.tv_nsec - t0->tv_nsec) / 1000000;
}

/* Whether ms have gone since t0: by the clock, or by the tries if refused. */
static int
waited_out(const struct timespec *t0, int clocked, unsigned tries,
	   unsigned step_ms, long ms)
{
	long	d = clocked ? ms_since(t0) : -1;

	return d >= 0 ? d >= ms : (long)tries * step_ms >= ms;
}

/* The byte the harness is asked to type.  Printable, not a control
 * character: ^C and ^Z are eaten by the line discipline (#397) and ^D is the
 * debugger break (#382), so any of those would test the wrong thing. */
#define	RX_EXPECT	'u'

static mach_port_t
wait_for_service(const char *name)
{
	mach_port_t	port = MACH_PORT_NULL;
	unsigned int	tries;

	for (tries = 0; tries < 200u; tries++) {
		if (netname_look_up(name_server_port, "", (char *)name,
				    &port) == KERN_SUCCESS)
			return port;
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 50);
	}
	return MACH_PORT_NULL;
}

/*
 * Find the tty among whatever char_server has attached.
 *
 * ⚠️ ASKED, not assumed to be device 1.  The id is assigned in the order
 * modules attach, so bundling ps2.so ahead of uart.so would renumber it --
 * and a test that hard-coded the number would then exercise the keyboard and
 * report about the serial port.
 */
/*
 * Whether a "uart" module attached at all.  The third arm is about the claim
 * uart.so makes on COM1; on a machine with no 16550 (a laptop without a
 * serial port -- #497's own bring-up box) the module's scratch test refuses
 * and nothing is claimed, and the arm has no question to ask.
 */
static int	have_uart;

static int
find_tty(mach_port_t char_port, chr_u32_t *dev_id_out)
{
	struct char_device_info	*list;
	vm_offset_t		devices = 0;
	mach_msg_type_number_t	devices_count = 0;
	chr_u32_t		n_devices = 0;
	kern_return_t		kr;
	unsigned int		i;
	int			found = 0;

	kr = char_query_devices(char_port, &devices, &devices_count,
				&n_devices);
	if (kr != KERN_SUCCESS) {
		printf("char_test: query_devices failed (kr=%d)\n", (int)kr);
		return -1;
	}

	list = (struct char_device_info *)devices;
	for (i = 0; i < (unsigned int)n_devices; i++) {
		printf("char_test: device %u is class %u, module \"%s\"\n",
		       (unsigned)list[i].id, (unsigned)list[i].class,
		       list[i].module_name);
		if (strcmp(list[i].module_name, "uart") == 0)
			have_uart = 1;
		if (!found && list[i].class == CHAR_CLASS_TTY) {
			*dev_id_out = (chr_u32_t)list[i].id;
			found = 1;
		}
	}

	(void)vm_deallocate(mach_task_self(), devices,
			    (vm_size_t)devices_count);
	return found ? 0 : -1;
}

int
main(int argc, char **argv)
{
	mach_port_t		char_port;
	struct uros_cap		tok;
	chr_u32_t		dev_id = 0;
	kern_return_t		kr;
	int			result = 0;
	int			written = 0;	/* #1032: bytes the tty took */
	int			passed = 0, arms = 0;
	char			out[64];
	char			in[CHR_BUF_MAX];
	mach_msg_type_number_t	in_count;
	unsigned int		tries;
	struct timespec		t0;
	int			clocked;

	(void)argc;
	(void)argv;

	printf("char_test: started (#497)\n");

	if (name_server_port == MACH_PORT_NULL) {
		printf("char_test: WRONG — no name server port in this task's "
		       "registered ports, so char_server cannot be reached "
		       "from here at all\n");
		printf("char_test: 0 of 3 arms passed -- WRONG\n");
		return 1;
	}

	char_port = wait_for_service("char");
	if (char_port == MACH_PORT_NULL) {
		printf("char_test: WRONG — \"char\" never appeared in the "
		       "name server; char_server did not publish itself\n");
		printf("char_test: 0 of 3 arms passed -- WRONG\n");
		return 1;
	}

	if (wait_for_service("cap_server") == MACH_PORT_NULL) {
		printf("char_test: WRONG — cap_server never appeared, so no "
		       "capability can be issued for the tty\n");
		printf("char_test: 0 of 3 arms passed -- WRONG\n");
		return 1;
	}

	if (find_tty(char_port, &dev_id) < 0) {
		printf("char_test: WRONG — char_server attached no device of "
		       "class TTY, so there is nothing to move a byte "
		       "through\n");
		printf("char_test: 0 of 3 arms passed -- WRONG\n");
		return 1;
	}
	printf("char_test: the tty is device %u\n", (unsigned)dev_id);

	/*
	 * The capability.  RESOURCE_SERIAL names the kind, dev_id names the
	 * instance, and CHAR_CAP_TTY_RW is the pair of operations below --
	 * which is the whole of what this task is provisioned for by
	 * char_test.manifest.  A refusal here is a real failure and not a
	 * reason to carry on without one: char_server's read and write both
	 * verify the token, so a test that proceeded with an empty one would
	 * be testing the refusal path and calling it the tty.
	 */
	memset(&tok, 0, sizeof(tok));
	kr = cap_request(RESOURCE_SERIAL, (uint64_t)dev_id,
			 CHAR_CAP_TTY_RW, 0, &tok);
	if (kr != KERN_SUCCESS) {
		printf("char_test: WRONG — cap_request(RESOURCE_SERIAL, "
		       "dev=%u, TTY_RW) refused (kr=%d)\n",
		       (unsigned)dev_id, (int)kr);
		printf("char_test: 0 of 3 arms passed -- WRONG\n");
		return 1;
	}

	kr = char_device_open(char_port, (const char *)&tok,
			      (mach_msg_type_number_t)sizeof(tok), dev_id);
	if (kr != KERN_SUCCESS) {
		printf("char_test: WRONG — device_open(dev=%u) refused "
		       "(kr=%d)\n", (unsigned)dev_id, (int)kr);
		printf("char_test: 0 of 3 arms passed -- WRONG\n");
		return 1;
	}

	/*
	 * [1] OUT.  The line below leaves this task, crosses the MIG surface,
	 * reaches uart.so, and becomes bytes in a 16550's transmitter -- on
	 * x86-64 one device_io_port_write per byte, executed by the kernel
	 * because ring 3 may not.  Seeing it on the console IS the arm; there
	 * is no reply that could stand in for it, which is why the text says
	 * so on the wire itself.
	 */
	arms++;
	strcpy(out, "char_test: [1] this line left through char_server\r\n");
	result = 0;
	written = 0;
	kr = char_tty_write(char_port, (const char *)&tok,
			    (mach_msg_type_number_t)sizeof(tok), dev_id, 0,
			    out, (mach_msg_type_number_t)strlen(out),
			    &result, &written);
	if (kr == KERN_SUCCESS && result == CHR_OK
	    && written == (int)strlen(out)) {
		printf("char_test: [1] tty_write accepted %u bytes — the line "
		       "above this one is what came out of the port\n",
		       (unsigned)strlen(out));
		passed++;
	} else {
		printf("char_test: [1] WRONG — tty_write kr=%d result=%d, "
		       "%d of %u bytes taken\n", (int)kr, result, written,
		       (unsigned)strlen(out));
	}

	/*
	 * [2] IN.  Poll until a byte shows up or the budget runs out, and
	 * say which of the three happened.
	 */
	arms++;
	in_count = 0;
	clocked = getclock(TIMEOFDAY, &t0) == 0;
	for (tries = 0; !waited_out(&t0, clocked, tries, RX_WAIT_MS, RX_TOTAL_MS);
	     tries++) {
		in_count = (mach_msg_type_number_t)sizeof(in);
		result = 0;
		kr = char_tty_read(char_port, (const char *)&tok,
				   (mach_msg_type_number_t)sizeof(tok),
				   dev_id, 0, (chr_u32_t)sizeof(in),
				   in, &in_count, &result);
		if (kr != KERN_SUCCESS) {
			printf("char_test: [2] WRONG — tty_read kr=%d\n",
			       (int)kr);
			in_count = 0;
			break;
		}
		if (result != CHR_OK) {
			printf("char_test: [2] WRONG — tty_read result=%d\n",
			       result);
			in_count = 0;
			break;
		}
		if (in_count > 0)
			break;
		thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, RX_WAIT_MS);
	}

	if (kr != KERN_SUCCESS || result != CHR_OK) {
		/* already reported above */
	} else if (in_count == 0) {
		printf("char_test: [2] NOT ASKED — nothing was typed in %ld "
		       "ms, %u tries, so the input path was never exercised.  "
		       "Send a byte on the serial line to ask it (#563)\n",
		       clocked ? ms_since(&t0) : (long)tries * RX_WAIT_MS,
		       tries);
		arms--;
	} else if (in[0] == RX_EXPECT) {
		printf("char_test: [2] read back '%c' — a character went in "
		       "through char_server and the same one came out of "
		       "tty_read\n", in[0]);
		passed++;
	} else {
		printf("char_test: [2] WRONG — expected '%c', tty_read "
		       "returned '%c' (0x%02x) first of %u bytes\n",
		       RX_EXPECT, in[0], (unsigned)(unsigned char)in[0],
		       (unsigned)in_count);
	}

	/*
	 * [3] WHOSE PORT IS IT.  char_server claimed 0x3F8..0x3FF when uart.so
	 * attached; this task holds the device master port, and before #497
	 * that was enough to write any port behind no PCI BAR -- COM1 included,
	 * while a driver was mid-line on it.  Since #620 a port nobody claimed
	 * is refused too: COM2, which no driver here drives.
	 *
	 * And the half that makes the refusals mean anything: COM2 claimed by
	 * this task is written.  Without it a refusal of both would be equally
	 * consistent with a check that refuses every legacy port to everyone,
	 * which would take the drivers with it.
	 */
	arms++;
	if (!have_uart) {
		/*
		 * The third word (#563): with no uart module attached there is
		 * no claim on COM1, a write to it would be ALLOWED, and the arm
		 * below would call that "the claim did not take".  It did not
		 * exist.
		 */
		printf("char_test: [3] NOT ASKED — no uart module attached on "
		       "this machine, so there is no claim on COM1 to test "
		       "(#563)\n");
		arms--;
	} else {
		mach_port_t	host = MACH_PORT_NULL, device = MACH_PORT_NULL;
		mach_port_t	lw = MACH_PORT_NULL, lp = MACH_PORT_NULL;
		mach_port_t	sec = MACH_PORT_NULL;
		kern_return_t	mine, bare, claim, claimed;
		natural_t	released = 0, klog_from = 0;
		unsigned int	tries;

		kr = bootstrap_ports(bootstrap_port, &host, &device,
				     &lw, &lp, &sec);
		if (kr != KERN_SUCCESS) {
			printf("char_test: [3] WRONG — bootstrap_ports "
			       "kr=%d, so this arm cannot hold the master "
			       "port it is about\n", (int)kr);
		} else {
			mine  = device_io_port_write(device, COM1_SCRATCH,
						     1, 0x5Au);
			bare  = device_io_port_write(device, COM2_SCRATCH,
						     1, 0x5Au);
			/*
			 * Four legacy slots, char_server holding three, and a
			 * released one retiring through a grace period (#538):
			 * a full table is waited out for a second.
			 */
			claim = KERN_RESOURCE_SHORTAGE;
			/*
			 * #1009: fifty tries 20 ms apart, counted: a claim
			 * slot comes free when other tasks' claims have
			 * retired, a number of chances given them and not a
			 * time.  Bounded by a second of the clock, act_test's
			 * rpc_pair_start() lost its thread at one processor
			 * under TCG (27/11).
			 */
			for (tries = 0; claim == KERN_RESOURCE_SHORTAGE &&
			     tries < 50; tries++) {
				if (tries != 0)
					thread_switch(MACH_PORT_NULL,
						      SWITCH_OPTION_WAIT, 20);
				claim = device_io_port_claim(device,
							     COM2_SCRATCH, 1,
							     &released,
							     &klog_from);
			}
			claimed = claim;
			if (claim == KERN_SUCCESS) {
				claimed = device_io_port_write(device,
							       COM2_SCRATCH,
							       1, 0x5Au);
				(void) device_io_port_unclaim(device,
							      COM2_SCRATCH);
			}

			if (mine == KERN_NO_ACCESS && bare == KERN_NO_ACCESS
			    && claimed == KERN_SUCCESS) {
				printf("char_test: [3] COM1 0x%x is refused "
				       "to this task, COM2 0x%x too until "
				       "this task claims it, and then it is "
				       "written — the port has an owner, and "
				       "the check is about the claim and not "
				       "about legacy ports (#497, #620)\n",
				       COM1_SCRATCH, COM2_SCRATCH);
				passed++;
			} else if (mine == KERN_SUCCESS) {
				printf("char_test: [3] WRONG — this task "
				       "wrote COM1 0x%x while char_server was "
				       "driving it; the claim did not take\n",
				       COM1_SCRATCH);
			} else if (bare == KERN_SUCCESS) {
				printf("char_test: [3] WRONG — this task "
				       "wrote COM2 0x%x without claiming it; "
				       "a port nobody claimed is every "
				       "task's again (#620)\n", COM2_SCRATCH);
			} else if (claim == KERN_RESOURCE_SHORTAGE) {
				printf("char_test: [3] NOT ASKED — COM1 and "
				       "COM2 were refused to this task, but "
				       "every legacy claim slot stayed taken "
				       "or retiring for a second, so COM2 "
				       "could not be claimed to show the way "
				       "in (#620)\n");
				arms--;
			} else {
				printf("char_test: [3] WRONG — COM1 gave %d "
				       "and COM2 %d, but COM2 claimed gave %d "
				       "(the claim %d); a claim must be the "
				       "way in (#620)\n", (int)mine,
				       (int)bare, (int)claimed, (int)claim);
			}
		}
	}

	/*
	 * [4] PAST THE RING (#1009).  Four lines of CHR_BUF_MAX bytes each, one
	 * tty_write apiece, 16384 bytes against uart.so's transmit ring of 8192:
	 * the third finds the ring full, and the fourth waits on it from its
	 * first bytes, its writer kicking the chip itself between yields (#497).
	 * #1009 gave that wait up after 1280 ms of the clock however few looks
	 * the writer had had, and a writer kept off the processor that long lost
	 * what it was writing: the kernel's log, in 6 of 40 boots of entry 14
	 * @char under TCG on GitHub's runners (28/11).  It now gives up after 64
	 * yields and the 1280 ms, both.
	 *
	 * 🔴 WHAT CAME OUT IS THE ARM, as in [1]: the harness asks for the fourth
	 * line's end, ARM4_END.  And since #1032 the answer says it too: each
	 * write must be answered CHR_OK with all its bytes taken, and one that
	 * uart.so cut short is answered CHR_ERR_DROPPED with the bytes it took,
	 * which this arm calls WRONG itself.  A line ends each write, so the
	 * kernel's lines can fall between these but not inside one.
	 */
	arms++;
	{
		static char	line[CHR_BUF_MAX];
		size_t		n, tail = strlen(ARM4_END);
		int		w;

		result = CHR_OK;
		kr = KERN_SUCCESS;
		for (w = 1; w <= ARM4_WRITES; w++) {
			n = (size_t)snprintf(line, sizeof line, "char_test: [4] "
					     "write %d of %d, %u bytes, past "
					     "uart.so's transmit ring ", w,
					     ARM4_WRITES, (unsigned)CHR_BUF_MAX);
			memset(line + n, '.', sizeof line - n);
			if (w == ARM4_WRITES)
				memcpy(line + sizeof line - 2 - tail, ARM4_END,
				       tail);
			line[sizeof line - 2] = '\r';
			line[sizeof line - 1] = '\n';
			written = 0;
			kr = char_tty_write(char_port, (const char *)&tok,
					    (mach_msg_type_number_t)sizeof(tok),
					    dev_id, 0, line,
					    (mach_msg_type_number_t)sizeof line,
					    &result, &written);
			if (kr != KERN_SUCCESS || result != CHR_OK
			    || written != (int)sizeof line)
				break;
		}
		if (w > ARM4_WRITES) {
			printf("char_test: [4] tty_write took the %d writes "
			       "of %u bytes whole — the fourth line above ends "
			       "as the harness asks if none of its bytes was "
			       "dropped\n", ARM4_WRITES, (unsigned)CHR_BUF_MAX);
			passed++;
		} else if (kr == KERN_SUCCESS && result == CHR_ERR_DROPPED) {
			printf("char_test: [4] WRONG — write %d of %d was cut "
			       "short: %d of %u bytes taken and the rest "
			       "dropped, as tty_write answered (#1032)\n", w,
			       ARM4_WRITES, written, (unsigned)CHR_BUF_MAX);
		} else {
			printf("char_test: [4] WRONG — tty_write %d of %d: "
			       "kr=%d result=%d, %d of %u bytes taken\n", w,
			       ARM4_WRITES, (int)kr, result, written,
			       (unsigned)CHR_BUF_MAX);
		}
	}

	printf("char_test: %d of %d arms passed%s\n", passed, arms,
	       passed == arms ? "" : " -- WRONG");
	return (passed == arms) ? 0 : 1;
}
