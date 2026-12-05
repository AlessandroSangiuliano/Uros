/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * uart_irq_model -- uart.so's interrupt handler against a model of the 16550,
 * on the build machine (#1034).
 *
 * 🔑 A HOST TEST, for the reason pci_bar_test is one (#427).  The windows it
 * asks about are microseconds long: a byte that comes in between a write of
 * THR and the first read of IIR of the call that write queued, while THRI is
 * pending; a byte that comes in after a pass's last look at LSR.  No boot
 * opens them on purpose, and a check that waited for one would be a check
 * that never ran.
 *
 * The driver is uart.c itself, included below.  The kernel's
 * device_io_port_read and device_io_port_write reach a 16550 modelled from
 * PC16550D (SNLS378C, May 2015):
 *   - INTR is high while any interrupt IER enables is pending (the INTR pin);
 *   - IIR names the highest of them: a byte in before THRI (8.6.5, Table 5);
 *   - THRI is reset by the read of IIR that names it, or by a write of THR;
 *   - a byte in is pending while the receive FIFO holds one, its trigger
 *     being the one byte uart.so asks for.
 * Where the datasheet leaves the transmitter's timing to the wire, the model
 * takes qemu's: a byte written to THR is sent at once, and THRI is pending
 * again as the write returns, so every write of THR lowers INTR and raises it
 * again unless something else holds it.
 *
 * IRQ 4 is an edge line, and #381 leaves it unmasked: a rise of INTR queues a
 * call, as the kernel's top half counts it and its bottom half sends one
 * message for what it took (device_master.c), and INTR staying high queues
 * nothing.  The calls are made until none is queued.
 *
 * Each scenario has a writer put bytes in the transmit ring, the ring held by
 * the writer through the first call or not, and bytes come in at chosen port
 * accesses: the first at every access of the run in turn, a second some
 * accesses after the first is read, as qemu hands the UART the next byte once
 * the one before it is read.  Then it asks that every byte in was read and
 * every byte out sent.  A flood asks the bound: more bytes in, one after
 * another, than one call's passes take.
 */

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * The driver's own lines go through this, and are kept only with -v: a run
 * makes thousands of calls.  <stdio.h> is included above, so the name changes
 * in uart.c's code alone.
 */
static int model_says;

static int model_printf(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

static int
model_printf(const char *fmt, ...)
{
	va_list	ap;
	int	n;

	if (!model_says)
		return 0;
	va_start(ap, fmt);
	n = vprintf(fmt, ap);
	va_end(ap);
	return n;
}

#define printf model_printf
#include "modules/uart.c"
#undef printf

/* ============================================================
 * The 16550.
 * ============================================================ */

#define M_IER_RDI	0x01u
#define M_IER_THRI	0x02u
#define M_IIR_NONE	0x01u
#define M_IIR_THRI	0x02u
#define M_IIR_RDI	0x04u

static struct {
	uint8_t		ier, lcr, mcr, scr;
	uint8_t		rx[64];
	unsigned int	rx_n;
	int		thr_ipending;	/* THRI pending, as qemu's serial.c keeps it */
	int		intr;		/* the INTR pin */
	unsigned long	sent;		/* bytes written to THR */
} chip;

static unsigned long	m_access;	/* port accesses since the run began */
static unsigned long	m_rises;	/* rises of INTR no call has taken */
static unsigned long	m_again;	/* calls the driver asked again */
static unsigned long	m_calls;	/* calls made */

/*
 * The bytes the scenario puts in.  The first comes in at access in_first;
 * each next one `in_gap' accesses after the read of RBR that took the one
 * before it, as qemu's chardev hands the UART a byte once the one before it is
 * read.  in_gap 0 means at the very access after that read.
 */
static unsigned long	in_first;
static unsigned long	in_gap;
static unsigned int	in_total;	/* bytes the scenario puts in */
static unsigned int	in_given;	/* bytes put in so far */
static unsigned long	in_due;		/* access at which the next comes */
static int		in_waiting;	/* the next one waits for a read */
/*
 * Or a sender faster than the reader: a byte at every access while the
 * receive FIFO has room, its 16 bytes kept full, as a wire at speed keeps a
 * reader that takes longer than a character time a byte.  qemu hands over one
 * byte at a time and never does this; a 16550 behind a real line does.
 */
static int		in_fifo;

static uint8_t
m_iir_id(void)
{
	if ((chip.ier & M_IER_RDI) && chip.rx_n != 0)
		return M_IIR_RDI;
	if ((chip.ier & M_IER_THRI) && chip.thr_ipending)
		return M_IIR_THRI;
	return M_IIR_NONE;
}

static void
m_update(void)
{
	int level = m_iir_id() != M_IIR_NONE;

	if (level && !chip.intr)
		m_rises++;
	chip.intr = level;
}

/* What is due at this access comes in before the access is served. */
static void
m_tick(void)
{
	if (in_fifo && in_given < in_total && m_access >= in_due
	    && chip.rx_n < 16u) {
		chip.rx[chip.rx_n++] = (uint8_t)('a' + in_given % 26u);
		in_given++;
		m_update();
	} else if (!in_fifo && !in_waiting && in_given < in_total
	    && m_access >= in_due && chip.rx_n < sizeof chip.rx) {
		chip.rx[chip.rx_n++] = (uint8_t)('a' + in_given % 26u);
		in_given++;
		in_waiting = 1;
		m_update();
	}
	m_access++;
}

static uint8_t
m_read(unsigned int off)
{
	uint8_t v = 0;

	switch (off) {
	case 0:
		if (chip.rx_n != 0) {
			v = chip.rx[0];
			memmove(chip.rx, chip.rx + 1, --chip.rx_n);
		}
		if (in_waiting) {
			in_waiting = 0;
			in_due = m_access + in_gap;
		}
		m_update();
		break;
	case 1:
		v = chip.ier;
		break;
	case 2:
		v = (uint8_t)(m_iir_id() | 0xC0u);	/* the FIFO is on */
		if (m_iir_id() == M_IIR_THRI) {
			chip.thr_ipending = 0;
			m_update();
		}
		break;
	case 3:
		v = chip.lcr;
		break;
	case 4:
		v = chip.mcr;
		break;
	case 5:
		v = (uint8_t)((chip.rx_n != 0 ? 0x01u : 0u) | 0x20u | 0x40u);
		break;
	case 7:
		v = chip.scr;
		break;
	default:
		break;
	}
	return v;
}

static void
m_write(unsigned int off, uint8_t v)
{
	switch (off) {
	case 0:
		chip.sent++;
		chip.thr_ipending = 0;		/* the write resets THRI ... */
		m_update();
		chip.thr_ipending = 1;		/* ... and qemu sends it at once */
		m_update();
		break;
	case 1:
		if ((v ^ chip.ier) & M_IER_THRI)
			chip.thr_ipending = (v & M_IER_THRI) != 0;
		chip.ier = v & 0x0Fu;
		m_update();
		break;
	case 2:
		if (v & 0x02u)
			chip.rx_n = 0;
		m_update();
		break;
	case 3:
		chip.lcr = v;
		break;
	case 4:
		chip.mcr = v;
		break;
	case 7:
		chip.scr = v;
		break;
	default:
		break;
	}
}

/* ============================================================
 * What uart.c calls: the kernel and char_server's core.
 * ============================================================ */

kern_return_t
device_io_port_read(mach_port_t master, natural_t port, natural_t size,
		    natural_t *data)
{
	(void)master;
	(void)size;
	m_tick();
	*data = m_read(port - UART_BASE);
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_write(mach_port_t master, natural_t port, natural_t size,
		     natural_t data)
{
	(void)master;
	(void)size;
	m_tick();
	m_write(port - UART_BASE, (uint8_t)data);
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_claim(mach_port_t master, natural_t port, natural_t count,
		     natural_t *console_released, natural_t *klog_from)
{
	(void)master;
	(void)port;
	(void)count;
	*console_released = 1;		/* the wire is the driver's */
	*klog_from = 0;
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_unclaim(mach_port_t master, natural_t port)
{
	(void)master;
	(void)port;
	return KERN_SUCCESS;
}

kern_return_t
device_io_port_set_divisor(mach_port_t master, natural_t port,
			   natural_t divisor, natural_t *readback)
{
	(void)master;
	(void)port;
	*readback = divisor;
	return KERN_SUCCESS;
}

mach_port_t char_core_device_port(void) { return 1; }
void char_core_set_wire_owned(int owned, unsigned int klog_from)
{
	(void)owned;
	(void)klog_from;
}
int char_core_ddb_break(void) { return -1; }
int char_tty_input_isig(void *priv, uint8_t byte)
{
	(void)priv;
	(void)byte;
	return 0;
}

int
char_core_irq_register(uint32_t irq, void (*handler)(void *), void *arg)
{
	(void)irq;
	(void)handler;
	(void)arg;
	return 0;
}

int char_core_irq_unregister(uint32_t irq) { (void)irq; return 0; }

int
char_core_irq_again(uint32_t irq)
{
	(void)irq;
	m_again++;
	return 0;
}

mach_port_t mach_task_self(void) { return 1; }
kern_return_t mach_port_deallocate(mach_port_t task, mach_port_t name)
{
	(void)task;
	(void)name;
	return KERN_SUCCESS;
}

mach_msg_return_t
mach_msg(mach_msg_header_t *msg, mach_msg_option_t option,
	 mach_msg_size_t send_size, mach_msg_size_t rcv_size,
	 mach_port_t rcv_name, mach_msg_timeout_t timeout, mach_port_t notify)
{
	(void)msg; (void)option; (void)send_size; (void)rcv_size;
	(void)rcv_name; (void)timeout; (void)notify;
	return MACH_MSG_SUCCESS;
}

void mach_print(const char *s) { fputs(s, stdout); }

kern_return_t
thread_switch(mach_port_t thread, int option, mach_msg_timeout_t time)
{
	(void)thread;
	(void)option;
	(void)time;
	return KERN_SUCCESS;
}

/* A clock that moves a millisecond each time it is read. */
int
getclock(int clock, struct timespec *ts)
{
	static long ms;

	(void)clock;
	ms++;
	ts->tv_sec = ms / 1000;
	ts->tv_nsec = (ms % 1000) * 1000000L;
	return 0;
}

/* ============================================================
 * The runs.
 * ============================================================ */

#define OUT_BYTES	40u		/* what the writer puts in the ring */
#define CALLS_MAX	100000ul

struct outcome {
	unsigned int	rx_read;	/* bytes in the driver's ring */
	unsigned int	rx_in_chip;	/* bytes still in the UART */
	unsigned long	sent;
	unsigned int	ring_left;	/* bytes still in the transmit ring */
	int		intr;
	uint8_t		iir;
	unsigned long	accesses;
	unsigned long	calls;
};

/*
 * A run: the writer's bytes, then the calls the rises queue, the ring held
 * by the writer through the first call when `hold', and `bytes_in' bytes put
 * in as in_first and in_gap say.
 */
static struct outcome
run(int hold, unsigned long first, unsigned long gap, unsigned int bytes_in,
    int fifo)
{
	static char		out[OUT_BYTES];
	struct uart_priv	*p;
	struct outcome		o;

	memset(&chip, 0, sizeof chip);
	memset(&uart_singleton, 0, sizeof uart_singleton);
	m_access = m_rises = m_again = m_calls = 0;
	in_total = 0;
	in_given = 0;
	in_waiting = 0;
	in_fifo = 0;

	p = uart_probe(NULL);
	if (p == NULL || uart_attach(p) != 0) {
		printf("uart_irq_model: WRONG -- the model's 16550 was not "
		       "attached\n");
		exit(1);
	}

	memset(out, 'x', sizeof out);
	(void)uart_tty_write(p, out, sizeof out);

	/* From here the scenario's accesses are counted. */
	m_access = 0;
	in_first = first;
	in_gap = gap;
	in_total = bytes_in;
	in_due = first;
	in_fifo = fifo;

	if (hold) {
		(void)pthread_mutex_lock(&p->tx_lock);
		m_rises = 0;
		m_again = 0;
		m_calls++;
		uart_irq_handler(p);
		uart_tx_unlock(p);		/* the writer lets go, and rescues */
	}
	while ((m_rises != 0 || m_again != 0 || in_given < in_total)
	       && m_calls < CALLS_MAX) {
		if (m_rises == 0 && m_again == 0) {
			/*
			 * Nothing queued and a byte still to come: the
			 * machine is idle, and the byte comes in now.
			 */
			if (in_waiting || chip.rx_n != 0)
				break;		/* a byte unread, no call: stuck */
			if (in_due > m_access)
				m_access = in_due;
			m_tick();
			continue;
		}
		m_rises = 0;
		m_again = 0;
		m_calls++;
		uart_irq_handler(p);
	}

	o.rx_read = (p->ring_head - p->ring_tail) & UART_RING_MASK;
	o.rx_in_chip = chip.rx_n;
	o.sent = chip.sent;
	o.ring_left = (p->tx_head - p->tx_tail) & UART_TX_RING_MASK;
	o.intr = chip.intr;
	o.iir = m_iir_id();
	o.accesses = m_access;
	o.calls = m_calls;
	return o;
}

static int
whole(const struct outcome *o, unsigned int bytes_in)
{
	return o->rx_read == bytes_in && o->rx_in_chip == 0
	       && o->sent == OUT_BYTES && o->ring_left == 0;
}

static void
say_wrong(const char *what, int hold, unsigned long first, unsigned long gap,
	  unsigned int bytes_in, const struct outcome *o)
{
	printf("uart_irq_model: WRONG -- %s: the ring %s through the first "
	       "call, the first byte in at access %lu, each next %lu after a "
	       "read: %u of %u bytes in read, %u still in the UART, %lu of %u "
	       "sent, %u left in the ring; INTR %s, IIR names %s, after %lu "
	       "calls -- %s\n", what, hold ? "held" : "free", first, gap,
	       o->rx_read, bytes_in, o->rx_in_chip, o->sent, OUT_BYTES,
	       /* not judged here (#839) */
	       o->ring_left, o->intr ? "HIGH" : "low",
	       o->iir == M_IIR_RDI ? "a byte in"
	       : o->iir == M_IIR_THRI ? "THRI" : "nothing", o->calls,
	       o->intr && o->calls < CALLS_MAX
	       ? "nothing will be delivered again" : "the run gave up");
}

int
main(int argc, char **argv)
{
	unsigned long	span, first, gap, scenarios = 0, wrong = 0;
	struct outcome	o;
	int		hold;

	model_says = argc > 1 && strcmp(argv[1], "-v") == 0;

	/* How many accesses the writer's bytes take with nothing in: the span
	 * the first byte is tried at, and some beyond it. */
	o = run(0, 1ul << 30, 0, 0, 0);
	if (!whole(&o, 0)) {
		say_wrong("with nothing in", 0, 0, 0, 0, &o);
		return 1;
	}
	span = o.accesses + 8;

	/* One byte, then two, at every access of the run, the ring free or
	 * held through the first call. */
	for (hold = 0; hold <= 1; hold++) {
		for (first = 0; first <= span; first++) {
			for (gap = 0; gap <= 24; gap++) {
				unsigned int bytes_in = gap == 0 ? 1u : 2u;

				o = run(hold, first, gap == 0 ? 0 : gap - 1,
					bytes_in, 0);
				scenarios++;
				if (!whole(&o, bytes_in)) {
					if (wrong == 0)
						say_wrong("a byte in beside the "
							  "writer's", hold,
							  first, gap == 0 ? 0
							  : gap - 1, bytes_in,
							  &o);
					wrong++;
				}
			}
		}
	}

	/* The bound: more bytes in than one call's passes take, 64 a pass and
	 * UART_IRQ_PASSES passes -- one at a time as qemu hands them over, and
	 * from a sender that keeps the FIFO full. */
	for (hold = 0; hold <= 1; hold++) {
		int fifo;

		for (fifo = 0; fifo <= 1; fifo++) {
			o = run(hold, 0, 0, 64u * UART_IRQ_PASSES + 100u, fifo);
			scenarios++;
			if (!whole(&o, 64u * UART_IRQ_PASSES + 100u)) {
				if (wrong == 0)
					say_wrong(fifo ? "a flood that keeps "
						  "the FIFO full" : "a flood "
						  "of bytes in", hold, 0, 0,
						  64u * UART_IRQ_PASSES + 100u,
						  &o);
				wrong++;
			}
		}
	}

	if (wrong != 0) {
		printf("uart_irq_model: WRONG in %lu of %lu scenarios\n", wrong,
		       scenarios);
		return 1;
	}
	printf("uart_irq_model: %lu scenarios, every byte in read and every "
	       "byte out sent (#1034)\n", scenarios);
	return 0;
}
