/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * boot_files.c -- what the bundle does not hold, on x86-64: read from under "/", once a file
 * system is served there (#968).
 *
 * The bundle has what it takes to have a root: the HAL, the drivers of the disks, the file
 * system's server.  What bootstrap.conf names after those may be on that root instead, in
 * /mach_servers, and bootstrap reads it as any program reads a file.  It opens no disk and
 * asks for no capability on one: until #968 it did, by the name of a partition that
 * block_device_server published.
 *
 * 🔑 IT WAITS FOR A FACT, and never for so many seconds (#520): "/" is served, or nobody that
 * this list has started is there to serve it.  A disk that takes long is waited for.
 */

#include "bootstrap.h"

#include <stdio.h>
#include <string.h>

#include <mach.h>
#include <mach/message.h>
#include <libvfs.h>
#include <servers/netname.h>
#include <servers/netname_defs.h>

#include "bundle.h"
#include "file_system.h"

/* A path of bootstrap.conf's, and what of it is a path under "/". */
#define BOOT_DEVICE	"/dev/" BOOT_DEVICE_NAME
#define WHO_MOUNTS	"ext_server"

static mach_port_t	told;		/* once, when "/" is served */
static volatile int	served, untold;

/* Whether a server that mounts file systems has been started, and lives. */
static int
somebody_mounts(void)
{
	int	i;

	for (i = 0; i < nservers; i++)
		if (servers[i].task_port != MACH_PORT_NULL &&
		    !(servers[i].flags & SERVER_DIED_F) &&
		    strcmp(boot_program_name(servers[i].server_name), WHO_MOUNTS) == 0)
			return 1;
	return 0;
}

static int
served_or_never(void)
{
	return served || untold || !somebody_mounts();
}

/* The name server is asked to say when, on a port that the service thread receives on. */
static kern_return_t
watch_the_root(void)
{
	kern_return_t	kr;

	if (told != MACH_PORT_NULL)
		return KERN_SUCCESS;
	kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &told);
	if (kr != KERN_SUCCESS)
		return kr;
	kr = mach_port_move_member(mach_task_self(), told, bootstrap_set);
	if (kr == KERN_SUCCESS)
		kr = netname_notify_mount(name_server_port, (char *)"/", told);
	if (kr != KERN_SUCCESS) {
		(void)mach_port_mod_refs(mach_task_self(), told, MACH_PORT_RIGHT_RECEIVE,
					 -1);
		told = MACH_PORT_NULL;
	}
	return kr;
}

int
boot_disk_open(const char *path, struct file *fp)
{
	static char	said[64];
	const size_t	device = sizeof BOOT_DEVICE - 1;
	vm_address_t	data;
	vm_size_t	bytes;
	kern_return_t	kr;

	if (strncmp(path, BOOT_DEVICE "/", device + 1) != 0)
		return FS_NO_ENTRY;
	path += device;
	if (!served && somebody_mounts()) {
		if (name_server_port == MACH_PORT_NULL)
			name_server_port = bootstrap_name_server_port();
		printf("%s: %s is not in the bundle: read once \"/\" is served (#968)\n",
		       program_name, path);
		kr = watch_the_root();
		if (kr != KERN_SUCCESS) {
			printf("%s: \"/\" could not be watched (0x%x)\n", program_name, kr);
			return FS_NO_ENTRY;
		}
		bootstrap_wait_until(served_or_never);
	}
	if (!served) {
		printf("%s: %s is not in the bundle, and no " WHO_MOUNTS " is there to "
		       "mount what may have it (#968)\n", program_name, path);
		return FS_NO_ENTRY;
	}
	kr = vfs_read_whole(path, UINT32_MAX, &data, &bytes);
	if (kr != KERN_SUCCESS) {
		printf("%s: %s was not read from \"/\" (0x%x)\n", program_name, path, kr);
		return FS_NO_ENTRY;
	}
	if (bundle_file_of(data, bytes, fp) != 0) {
		(void)vm_deallocate(mach_task_self(), data, bytes);
		return FS_INVALID_FS;
	}
	/* A program is opened twice, to look at it and to load it, and is said once. */
	if (strcmp(said, path) != 0) {
		printf("%s: %s is read from \"/\", %lu bytes (#968)\n", program_name, path,
		       (unsigned long)bytes);
		strlcpy(said, path, sizeof said);
	}
	return 0;
}

/* Whoever would read "/" for the thread that answers the servers may be waiting for it. */
int
boot_disk_open_now(const char *path, struct file *fp)
{
	(void)path;
	(void)fp;
	return FS_NO_ENTRY;
}

void
boot_server_started(struct server *sp, int last)
{
	(void)sp;
	(void)last;
}

/* This task alone has the port, and gave the name server the one right to send to it: what
 * comes is its word, once, or the kernel's that it will give none.  The right that it brings,
 * to the mount's port, is not kept. */
int
boot_files_demux(mach_msg_header_t *in, mach_msg_header_t *out)
{
	if (told == MACH_PORT_NULL || served || untold || in->msgh_local_port != told)
		return 0;
	if (in->msgh_id == NETNAME_NOTIFY_MOUNT_MSID)
		served = 1;
	else
		untold = 1;
	mach_msg_destroy(in);
	(void)mach_port_mod_refs(mach_task_self(), told, MACH_PORT_RIGHT_RECEIVE, -1);
	bootstrap_wake();
	((mig_reply_error_t *)out)->RetCode = MIG_NO_REPLY;
	out->msgh_size = sizeof(mig_reply_error_t);
	return 1;
}
