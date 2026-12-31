/*
 * Copyright 1991-1998 by Open Software Foundation, Inc. 
 *              All Rights Reserved 
 *  
 * Permission to use, copy, modify, and distribute this software and 
 * its documentation for any purpose and without fee is hereby granted, 
 * provided that the above copyright notice appears in all copies and 
 * that both the copyright notice and this permission notice appear in 
 * supporting documentation. 
 *  
 * OSF DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE 
 * INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS 
 * FOR A PARTICULAR PURPOSE. 
 *  
 * IN NO EVENT SHALL OSF BE LIABLE FOR ANY SPECIAL, INDIRECT, OR 
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM 
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN ACTION OF CONTRACT, 
 * NEGLIGENCE, OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION 
 * WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. 
 */
/*
 * MkLinux
 */
/* 
 * Mach Operating System
 * Copyright (c) 1991,1990,1989,1988 Carnegie Mellon University
 * All Rights Reserved.
 * 
 * Permission to use, copy, modify and distribute this software and its
 * documentation is hereby granted, provided that both the copyright
 * notice and this permission notice appear in all copies of the
 * software, derivative works or modified versions, and any portions
 * thereof, and that both notices appear in supporting documentation.
 * 
 * CARNEGIE MELLON ALLOWS FREE USE OF THIS SOFTWARE IN ITS "AS IS"
 * CONDITION.  CARNEGIE MELLON DISCLAIMS ANY LIABILITY OF ANY KIND FOR
 * ANY DAMAGES WHATSOEVER RESULTING FROM THE USE OF THIS SOFTWARE.
 * 
 * Carnegie Mellon requests users of this software to return to
 * 
 *  Software Distribution Coordinator  or  Software.Distribution@CS.CMU.EDU
 *  School of Computer Science
 *  Carnegie Mellon University
 *  Pittsburgh PA 15213-3890
 * 
 * any improvements or extensions that they make and grant Carnegie Mellon
 * the rights to redistribute these changes.
 */

/*
 * Bootstrap task definitions
 */
#include <string.h>
#include <mach.h>
#include <sa_mach.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <device/device_types.h>
#include <mach/boot_info.h>
#include "file_system.h"
#include <mach/boolean.h>
#include <mach_debug/mach_debug.h>

/*
 * I/O console synchronization
 */
extern pthread_mutex_t	io_mutex;
extern pthread_cond_t	io_condition;
extern boolean_t	io_in_progress;

#define	BOOTSTRAP_IO_LOCK()					\
{								\
	pthread_mutex_lock(&io_mutex);				\
	while (io_in_progress)					\
		pthread_cond_wait(&io_condition, &io_mutex);	\
	io_in_progress = TRUE;					\
	pthread_mutex_unlock(&io_mutex);			\
}

#define	BOOTSTRAP_IO_UNLOCK()					\
{								\
	pthread_mutex_lock(&io_mutex);				\
	io_in_progress = FALSE;					\
	pthread_mutex_unlock(&io_mutex);			\
	pthread_cond_signal(&io_condition);			\
}

#define	HEADER_MAX	128

typedef struct objfmt *objfmt_t;
typedef struct objfmt_switch *objfmt_switch_t;

struct objfmt {
    struct loader_info info;
    objfmt_switch_t fmt;
};

struct objfmt_switch {
    const char *name;
    int (*recog)(struct file *, objfmt_t, void *);
    int (*load)(struct file *, objfmt_t, void *);
    void (*symload)(struct file *, mach_port_t, task_port_t, const char *,
		    objfmt_t);
};

extern objfmt_switch_t formats[];

/*
 * Base kernel address, max legal kernel addresss, and submap size for
 * loading the OSF/1 server into the kernel.  These will be initialized
 * during arg parging to machine-dependendent defaults, which can be
 * overridden with runtime flags.  See boot_dep.c
 */
extern unsigned long	unix_mapbase;
extern unsigned long	unix_mapend;

/* Should we automatically try to collocate all servers? (-k given) */
extern boolean_t	collocation_autotry;

/* Should we prohibit collocating any servers? (-u given) */
extern boolean_t	collocation_prohibit;

extern char *boot_device;
#define BOOT_DEVICE_NAME "boot_device"

/*
 * A program or a list of bootstrap.conf's, by its path there.  Returns a struct
 * file usable with read_file / file_size / close_file.  The bundle's, or
 * boot_disk_open()'s.  Defined in bootstrap.c; the main thread's alone, which
 * may wait for servers.
 */
extern int boot_open_file(const char *path, struct file *fp);

/*
 * What the bundle does not hold, which each machine finds its own way: its
 * boot_files.c.  boot_disk_open_now() waits for no server, and is for the thread
 * that answers them.
 */
extern int boot_disk_open(const char *path, struct file *fp);
extern int boot_disk_open_now(const char *path, struct file *fp);
/* A message for boot_files.c, taken: bootstrap_demux() asks it first. */
extern int boot_files_demux(mach_msg_header_t *in, mach_msg_header_t *out);

/* #511: this task's own port to cap_server, before what it first asks of it. */
extern void bootstrap_provision_self(void);

/* Issue #185: send right to the name_server task bootstrap launched. */
extern mach_port_t bootstrap_name_server_port(void);

/*
 * #744: cap_server's slot (service.c) -- the port bootstrap made for it, and
 * what waits on it refused from now on, when cap_server died first or is not
 * in bootstrap.conf.  Whether cap_server is up is its provisioning port now
 * (#743, bootstrap.c).
 */
extern mach_port_t bootstrap_cap_server_port(void);
extern void service_cap_server_refuse(void);
/* #744: bootstrap.c -- the server a bootstrap port is, by name, or NULL */
extern const char *bootstrap_server_name(mach_port_t bootstrap_port);
/* #744: bootstrap.c -- a slot taken or a server dead, for whoever waits */
extern void bootstrap_wake(void);
extern void bootstrap_wait_until(int (*fact)(void));

/* Attempt to load the server into the kernel's address space (collocate).  */
#define SERVER_IN_KERNEL_F 0x1
/* Wait for the server to indicate that it's done with startup processing
   before loading other servers.  */
#define SERVER_SERIALIZE_F 0x2
/* Server died, a notification was received */
#define SERVER_DIED_F	   0x4
/* Server is a data filename */
#define	SERVER_DATA_F	   0x8
/* #620: -H, for bootstrap_ports() to hand this server the master host port */
#define SERVER_HOST_PRIV_F 0x10
/* #620: -D, for bootstrap_ports() to hand this server the master device port */
#define SERVER_DEVICE_F	   0x20
/* #964: the drivers' bootstrap port, one for every driver: bootstrap_ports()
   hands it the kernel's driver's port, and not the master device port */
#define SERVER_DRIVER_F	   0x40

struct server {
	const char 	*symtab_name;
	const char 	*server_name;
        int		args_size;
        task_port_t	task_port;
	mach_port_t	bootstrap_port;	/* #620: its own; names it to us */

	unsigned int	flags;
	unsigned int	bootstrap_completed; /* Set upon receit of a
					        "bootstrap_completed"
						message for this server.  */
	unsigned long   mapsize;
	unsigned long   mapbase;
	unsigned long   mapend;
};

typedef struct server *server_entry_t;

/* boot_files.c: `sp' has been started, the `last' of the list or not. */
extern void boot_server_started(struct server *sp, int last);

extern int boot_load_program(mach_port_t, mach_port_t,
			     task_port_t, thread_port_t, 
			     unsigned int, 
			     const char *,
			     const char *,
			     unsigned long);

extern void parse_args(int, char **, char *);
extern void map_init(struct server **, boolean_t);  
extern char *strbuild(char *, ...);
extern kern_return_t bootstrap_notify_dead_name(mach_port_t name);

extern void set_regs(mach_port_t, task_port_t,
		     thread_port_t, struct loader_info *,
		     unsigned long, vm_size_t);

/*
 * The program's name: the last component of the path it was loaded from
 * (#488).  Bundle entries arrive as `/dev/boot_device/mach_servers/foo', and
 * what a program calls itself is the last part -- the rest says where this
 * boot happened to find it.
 */
extern const char *boot_program_name(const char *path);
extern int ex_get_header(struct file *, objfmt_t);

extern boolean_t is_kernel_loadable(struct server *, struct objfmt *);

void service_init(void);
/* #995: the four notifications bootstrap does not ask for, made as it starts. */
#ifndef NDEBUG
void notify_selftest(void);	/* #1037: a development build's */
#endif
extern boolean_t service_demux(mach_msg_header_t *, mach_msg_header_t *);
/* #744: the service.defs demux, which bootstrap_demux() asks too */
extern boolean_t service_server(mach_msg_header_t *, mach_msg_header_t *);

extern char *program_name;
extern struct server *servers;
extern int nservers;
extern mach_port_t bootstrap_set;
extern mach_port_t bootstrap_notification_port;
extern mach_port_t bootstrap_master_device_port;
extern task_port_t bootstrap_self;

#ifndef	PATH_MAX
#define PATH_MAX	512
/*
 * The switch parse_args() sets that was not already declared here (#422).
 *
 * ⚠️ `prompt' was declared `extern boolean_t' inside i386/boot_dep.c and again
 * inside POWERMAC/boot_dep.c -- one private copy per machine, for a variable
 * defined once in bootstrap.c -- while collocation_autotry and
 * collocation_prohibit, which the same function sets, were already declared in
 * this header a few lines below.  Half the inputs of one parser were public
 * and half were private, and nothing made that visible.
 */
extern boolean_t	prompt;

#endif	/* PATH_MAX */
