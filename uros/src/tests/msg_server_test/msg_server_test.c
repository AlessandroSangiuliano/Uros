/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 *
 * A right a server kept must survive the server's next message (#583).
 *
 * libmach's mach_msg_server swaps its two buffers on every reply, so the
 * reply buffer it hands the demux holds the request before last.  A demux
 * that takes a one-way message by hand sets RetCode to MIG_NO_REPLY and
 * leaves the header alone -- char_server does it for every IRQ, hal_server
 * for a dead name, bootstrap for a request to a port nobody has taken.  When
 * the request before last was complex, its COMPLEX bit made the loop skip
 * the MIG_NO_REPLY test: the old request went out as the reply to its spent
 * reply port, the send failed, and mach_msg_destroy() released the rights in
 * it.  Rights the server had kept.  In char_server that was the send right
 * of the shell's notify port, and the shell waited for input forever.
 *
 * Three messages, in an order the client fixes:
 *
 *   KEEP     complex RPC; the server keeps the two send rights it carries
 *   ONE-WAY  no reply port; the demux sets RetCode and nothing else
 *   PROBE    RPC; the server says what it still holds under those names
 *
 * The same fact is then asked from the other side: the client holds the
 * receive rights, so it can see whether any send right to them still exists.
 * Two halves that must agree.
 *
 * ⚠️ TWO rights, because of where the first one lies.  On x86-64 the body is
 * eight bytes, so the first descriptor's name is at offset 32 -- exactly where
 * mig_reply_error_t keeps RetCode.  The one-way demux's MIG_NO_REPLY lands on
 * that name, and the loop's destroy then deallocates 0xfffffecf instead: with
 * one descriptor this test passed on x86-64 with the defect in place
 * (measured).  The second descriptor lies past RetCode on both targets.
 */

#include <mach.h>
#include <mach/message.h>
#include <mach/mig_errors.h>
#include <mach/port.h>

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define MST_KEEP	7100
#define MST_ONEWAY	7101
#define MST_PROBE	7102

/* Long enough for a loaded machine, short enough that a lost reply is a
 * line in the log and not a boot that never ends. */
#define MST_RCV_MS	10000

#define MST_RIGHTS	2

typedef struct {
	mach_msg_header_t		head;
	mach_msg_body_t			body;
	mach_msg_port_descriptor_t	port[MST_RIGHTS];
} keep_request_t;

typedef struct {
	mach_msg_header_t	head;
	NDR_record_t		ndr;
	kern_return_t		ret_code;	/* where mig_reply_error_t has it */
	kern_return_t		refs_kr[MST_RIGHTS];
	mach_port_urefs_t	refs[MST_RIGHTS];
} probe_reply_t;

typedef union {
	mig_reply_error_t	error;
	probe_reply_t		probe;
	char			room[256];
} reply_buffer_t;

static mach_port_t server_port;
static mach_port_t kept[MST_RIGHTS];

static boolean_t
mst_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	mig_reply_error_t *r = (mig_reply_error_t *)out;
	int i;

	if (in->msgh_id == MST_ONEWAY) {
		/* char_server's IRQ path, field for field. */
		r->RetCode = MIG_NO_REPLY;
		r->Head.msgh_size = sizeof(mig_reply_error_t);
		return TRUE;
	}

	out->msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(in->msgh_bits), 0);
	out->msgh_remote_port = in->msgh_remote_port;
	out->msgh_local_port = MACH_PORT_NULL;
	out->msgh_id = in->msgh_id + 100;
	out->msgh_size = sizeof(mig_reply_error_t);
	r->NDR = NDR_record;

	if (in->msgh_id == MST_KEEP) {
		for (i = 0; i < MST_RIGHTS; i++)
			kept[i] = ((keep_request_t *)in)->port[i].name;
		r->RetCode = KERN_SUCCESS;
		return TRUE;
	}
	if (in->msgh_id == MST_PROBE) {
		probe_reply_t *p = (probe_reply_t *)out;

		p->ret_code = KERN_SUCCESS;
		for (i = 0; i < MST_RIGHTS; i++) {
			p->refs[i] = 0;
			p->refs_kr[i] = mach_port_get_refs(mach_task_self(),
				kept[i], MACH_PORT_RIGHT_SEND, &p->refs[i]);
		}
		out->msgh_size = sizeof(probe_reply_t);
		return TRUE;
	}
	r->RetCode = MIG_BAD_ID;
	return FALSE;
}

static void *
server_main(void *arg)
{
	(void)arg;
	(void)mach_msg_server(mst_demux, sizeof(reply_buffer_t), server_port, 0);
	printf("msg_server_test: the server loop returned -- WRONG\n");
	return NULL;
}

/* One RPC: send `req', wait at most MST_RCV_MS for the reply on `reply_port'. */
static mach_msg_return_t
rpc(mach_msg_header_t *req, mach_msg_size_t size, mach_port_t reply_port,
    reply_buffer_t *rep)
{
	mach_msg_return_t mr;

	mr = mach_msg(req, MACH_SEND_MSG, size, 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS)
		return mr;
	return mach_msg(&rep->error.Head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
			sizeof(*rep), reply_port, MST_RCV_MS, MACH_PORT_NULL);
}


/*
 * #998: an out-of-line array's count against its region.  migcom's server
 * stubs handed the routine the count the client wrote, and never compared it
 * with the size of the memory that came, which the kernel writes: a count
 * past the region made a server read past it.  [5], [6] and [7] make a
 * vm_write request to this task by hand, as its stub does (mach.defs, id
 * VMW_ID): libmach's vm_write() goes by a trap first, syscall_vm_write(), and
 * sends the message only when the trap is interrupted.  Its dataCnt is a page
 * more than the region it carries, then a byte less, and the kernel's stub,
 * written by migcom, must refuse both with MIG_TYPE_ERROR before vm_write()
 * runs, the word it would write staying as it was.  [7] is the control: the
 * count the region's, KERN_SUCCESS, and the word written.  The members are
 * the stub's own types, in its order, so that the compiler lays them out as
 * it lays out the stub's Request, on either target.
 */
#define VMW_ID		2027

typedef struct {
	mach_msg_header_t		head;
	mach_msg_body_t			body;
	mach_msg_ool_descriptor_t	data;
	NDR_record_t			ndr;
	vm_address_t			address;
	mach_msg_type_number_t		count;
} vmw_request_t;

static mach_msg_return_t
vmw_send(mach_port_t reply_port, vm_address_t to, vm_address_t from,
	 mach_msg_size_t size, mach_msg_type_number_t count, kern_return_t *ret)
{
	vmw_request_t		req;
	reply_buffer_t		rep;
	mach_msg_return_t	mr;

	memset(&req, 0, sizeof(req));
	req.head.msgh_bits = MACH_MSGH_BITS_COMPLEX
		| MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
				 MACH_MSG_TYPE_MAKE_SEND_ONCE);
	req.head.msgh_size = (mach_msg_size_t)(offsetof(vmw_request_t, count)
					       + sizeof(req.count));
	req.head.msgh_remote_port = mach_task_self();
	req.head.msgh_local_port = reply_port;
	req.head.msgh_id = VMW_ID;
	req.body.msgh_descriptor_count = 1;
	req.data.address = (void *)from;
	req.data.size = size;
	req.data.deallocate = FALSE;
	req.data.copy = MACH_MSG_VIRTUAL_COPY;
	req.data.type = MACH_MSG_OOL_DESCRIPTOR;
	req.ndr = NDR_record;
	req.address = to;
	req.count = count;
	mr = rpc(&req.head, req.head.msgh_size, reply_port, &rep);
	*ret = mr == MACH_MSG_SUCCESS ? rep.error.RetCode : 0;
	return mr;
}
int
main(int argc, char **argv)
{
	mach_port_t		gift[MST_RIGHTS], reply_port;
	keep_request_t		keep;
	mach_msg_header_t	oneway, probe;
	reply_buffer_t		rep;
	mach_port_status_t	st;
	mach_msg_type_number_t	cnt = MACH_PORT_RECEIVE_STATUS_COUNT;
	mach_msg_return_t	mr;
	kern_return_t		kr;
	pthread_t		server;
	int			i, passed = 0;

	(void)argc;
	(void)argv;

	printf("msg_server_test: started (#583)\n");

	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
			       &server_port) != KERN_SUCCESS
	    || mach_port_insert_right(mach_task_self(), server_port,
				      server_port, MACH_MSG_TYPE_MAKE_SEND)
	       != KERN_SUCCESS
	    || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				  &gift[0]) != KERN_SUCCESS
	    || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				  &gift[1]) != KERN_SUCCESS
	    || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
				  &reply_port) != KERN_SUCCESS) {
		printf("msg_server_test: no ports -- WRONG\n");
		return 1;
	}
	if (pthread_create(&server, NULL, server_main, NULL) != 0) {
		printf("msg_server_test: no server thread -- WRONG\n");
		return 1;
	}

	/* KEEP: the server is handed a send right to each `gift' and keeps them. */
	keep.head.msgh_bits = MACH_MSGH_BITS_COMPLEX
		| MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
				 MACH_MSG_TYPE_MAKE_SEND_ONCE);
	keep.head.msgh_size = sizeof(keep);
	keep.head.msgh_remote_port = server_port;
	keep.head.msgh_local_port = reply_port;
	keep.head.msgh_id = MST_KEEP;
	keep.body.msgh_descriptor_count = MST_RIGHTS;
	for (i = 0; i < MST_RIGHTS; i++) {
		keep.port[i].name = gift[i];
		keep.port[i].disposition = MACH_MSG_TYPE_MAKE_SEND;
		keep.port[i].type = MACH_MSG_PORT_DESCRIPTOR;
	}
	mr = rpc(&keep.head, sizeof(keep), reply_port, &rep);
	if (mr != MACH_MSG_SUCCESS || rep.error.RetCode != KERN_SUCCESS) {
		printf("msg_server_test: KEEP failed (mr=0x%x ret=%d) -- WRONG\n",
		       mr, mr == MACH_MSG_SUCCESS ? rep.error.RetCode : 0);
		return 1;
	}

	/* ONE-WAY: the reply buffer the server's loop now holds is KEEP. */
	oneway.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	oneway.msgh_size = sizeof(oneway);
	oneway.msgh_remote_port = server_port;
	oneway.msgh_local_port = MACH_PORT_NULL;
	oneway.msgh_id = MST_ONEWAY;
	mr = mach_msg(&oneway, MACH_SEND_MSG, sizeof(oneway), 0, MACH_PORT_NULL,
		      MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	if (mr != MACH_MSG_SUCCESS) {
		printf("msg_server_test: ONE-WAY failed (mr=0x%x) -- WRONG\n", mr);
		return 1;
	}

	/* PROBE: the server's own account of what it kept. */
	probe.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
					 MACH_MSG_TYPE_MAKE_SEND_ONCE);
	probe.msgh_size = sizeof(probe);
	probe.msgh_remote_port = server_port;
	probe.msgh_local_port = reply_port;
	probe.msgh_id = MST_PROBE;
	mr = rpc(&probe, sizeof(probe), reply_port, &rep);
	if (mr != MACH_MSG_SUCCESS) {
		printf("msg_server_test: PROBE got no reply (mr=0x%x) -- WRONG\n",
		       mr);
		return 1;
	}
	for (i = 0; i < MST_RIGHTS; i++) {
		int holds = rep.probe.refs_kr[i] == KERN_SUCCESS
			    && rep.probe.refs[i] == 1;
		int sender;

		printf("msg_server_test: [%d] the server holds right %d it kept: "
		       "get_refs kr=%d refs=%u -- %s\n", 2 * i + 1, i + 1,
		       rep.probe.refs_kr[i], (unsigned)rep.probe.refs[i],
		       holds ? "ok" : "WRONG");

		/* The other half: does any send right to it still exist? */
		cnt = MACH_PORT_RECEIVE_STATUS_COUNT;
		kr = mach_port_get_attributes(mach_task_self(), gift[i],
					      MACH_PORT_RECEIVE_STATUS,
					      (mach_port_info_t)&st, &cnt);
		sender = kr == KERN_SUCCESS && st.mps_srights != 0;
		printf("msg_server_test: [%d] its receiver sees a sender: kr=%d "
		       "srights=%u -- %s\n", 2 * i + 2, kr,
		       kr == KERN_SUCCESS ? (unsigned)st.mps_srights : 0u,
		       sender ? "ok" : "WRONG");
		passed += holds + sender;
	}

	/* #998: [5], [6] and [7], see vmw_send(). */
	{
		vm_address_t		from = 0, to = 0;
		volatile unsigned	*word;
		kern_return_t		k1, k2, ret;
		mach_msg_return_t	m;
		int			ok;

		k1 = vm_allocate(mach_task_self(), &from, vm_page_size, TRUE);
		k2 = vm_allocate(mach_task_self(), &to, vm_page_size, TRUE);
		if (k1 != KERN_SUCCESS || k2 != KERN_SUCCESS) {
			printf("msg_server_test: [5] WRONG -- no pages to write "
			       "with: vm_allocate %d and %d (#998)\n", k1, k2);
		} else {
			*(volatile unsigned *)from = 0x998;
			word = (volatile unsigned *)to;
			m = vmw_send(reply_port, to, from, vm_page_size,
				     2 * vm_page_size, &ret);
			ok = m == MACH_MSG_SUCCESS && ret == MIG_TYPE_ERROR
			     && *word == 0;
			printf("msg_server_test: [5] vm_write made by hand, its "
			       "count a page past the region it carries: mr=0x%x "
			       "ret=%d, the word %#x -- %s (#998)\n", m, ret,
			       *word, ok ? "ok" : "WRONG");
			passed += ok;
			m = vmw_send(reply_port, to, from, vm_page_size,
				     vm_page_size - 1, &ret);
			ok = m == MACH_MSG_SUCCESS && ret == MIG_TYPE_ERROR
			     && *word == 0;
			printf("msg_server_test: [6] and its count a byte short of "
			       "the region: mr=0x%x ret=%d, the word %#x -- %s "
			       "(#998)\n", m, ret, *word, ok ? "ok" : "WRONG");
			passed += ok;
			m = vmw_send(reply_port, to, from, vm_page_size,
				     vm_page_size, &ret);
			ok = m == MACH_MSG_SUCCESS && ret == KERN_SUCCESS
			     && *word == 0x998;
			printf("msg_server_test: [7] and the control, its count the "
			       "region's: mr=0x%x ret=%d, the word %#x -- %s "
			       "(#998)\n", m, ret, *word, ok ? "ok" : "WRONG");
			passed += ok;
		}
		(void)vm_deallocate(mach_task_self(), from, vm_page_size);
		(void)vm_deallocate(mach_task_self(), to, vm_page_size);
	}

	printf("msg_server_test: %d of %d arms passed%s\n", passed,
	       2 * MST_RIGHTS + 3,
	       passed == 2 * MST_RIGHTS + 3 ? "" : " -- WRONG");
	return passed == 2 * MST_RIGHTS + 3 ? 0 : 1;
}
