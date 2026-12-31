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
 * Copyright (c) 1991,1990 Carnegie Mellon University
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
 * A file opened on a device: by the kernel's name for the device, or on a port that the
 * caller has.  Apart from file_system.c, which works on a file opened by any other means
 * as well, so that a program that opens no device links no file system (#968).
 */

#include "file_system.h"
#include "externs.h"
#include <stdlib.h>
#include <stdio.h>
#include <device/device.h>
#include <device/device_types.h>

security_token_t null_security_token;

#if DEBUG
extern int debug;
extern void print_fp(struct file *fp);
#endif

/*
 * Open a file.
 */
int
open_file(
	mach_port_t master_device_port,
	const char *path,
        struct file *fp)
{
	register char	*cp, *component;
	register int	c;	/* char */
	register int	rc;
	char	        *namebuf;
	fs_ops_t	*fs_ops;

	if (path == 0 || *path == '\0') {
	    return FS_NO_ENTRY;
	}

#if	DEBUG
	if(debug)
		printf("open_file(%s)\n", path);
#endif  

	namebuf = (char*)malloc(strlen(path)+1);

	/*
	 * Copy name into buffer to allow modifying it.
	 */
	strcpy(namebuf, path);

	/*
	 * Look for '/dev/xxx' at start of path, for
	 * root device.
	 */
	if (!strprefix(namebuf, "/dev/")) {
		printf("no device name\n");
		free(namebuf);
		return FS_NO_ENTRY;
	}

	cp = namebuf + 5;	/* device */
	component = cp;
	while ((c = *cp) != '\0' && c != '/') {
	    	cp++;
	}

	*cp = '\0';

	rc = device_open(master_device_port, MACH_PORT_NULL,
			 D_READ|D_WRITE, null_security_token,
			 component, &fp->f_dev.dev_port);

	if (rc) {
		printf("open_file: device_open(%s) failed rc=%d\n", component, rc);
		free(namebuf);
		return rc;
	}

	fp->f_dev.rec_size = dev_rec_size(fp->f_dev.dev_port);
	fp->f_dev.blk = NULL;
	fp->f_dev.cache = NULL;
	fp->f_dev.mount_data = NULL;

	if (c == 0) {
		free(namebuf);
	   	fp->f_private = 0;
	    	return KERN_SUCCESS;
	}

	*cp = c;

	for (fs_ops = fs_switch; *fs_ops; fs_ops++) {
#if DEBUG
		printf("open %x\n", (*fs_ops)->open_file);
#endif
		/* Allocate per-mount state if the FS needs it */
		if ((*fs_ops)->mount_size > 0 && fp->f_dev.mount_data == NULL) {
			vm_allocate(mach_task_self(),
				    (vm_address_t *)&fp->f_dev.mount_data,
				    (*fs_ops)->mount_size, TRUE);
		}

		rc = (*(*fs_ops)->open_file)(&fp->f_dev, cp, &fp->f_private);
#if DEBUG
		printf("open func returns %x\n", rc);
#endif
		if (rc == 0)
			break;

		/* FS probe failed — free mount_data if we allocated it */
		if ((*fs_ops)->mount_size > 0 && fp->f_dev.mount_data != NULL) {
			vm_deallocate(mach_task_self(),
				      (vm_offset_t)fp->f_dev.mount_data,
				      (*fs_ops)->mount_size);
			fp->f_dev.mount_data = NULL;
		}
	}

	if (rc == 0)
		fp->f_ops = *fs_ops;

#if	DEBUG
	if (debug) {
		printf("open_file returns %x\n", rc);
		print_fp(fp);
	}
#endif
	free(namebuf);
	return rc;
}

/*
 * open_file_on_port — Issue #185 stage-2 entry point.
 *
 * Same as open_file() but takes an already-opened device port (typically
 * a BDS handle minted by device_open_cap on a partition) and a path
 * relative to that device.  No "/dev/<name>/" prefix, no device_open;
 * the caller owns the port.  Used by the bootstrap server to load late
 * binaries via block_device_server once the userspace stack is up.
 */
int
open_file_on_port(
	mach_port_t dev_port,
	const char *path,
	struct file *fp)
{
	fs_ops_t *fs_ops;
	int rc = FS_NO_ENTRY;

	if (path == NULL || *path == '\0')
		return FS_NO_ENTRY;

	fp->f_dev.dev_port  = dev_port;
	fp->f_dev.rec_size  = dev_rec_size(dev_port);
	fp->f_dev.blk       = NULL;
	fp->f_dev.cache     = NULL;
	fp->f_dev.mount_data = NULL;

	for (fs_ops = fs_switch; *fs_ops; fs_ops++) {
		if ((*fs_ops)->mount_size > 0 && fp->f_dev.mount_data == NULL) {
			vm_allocate(mach_task_self(),
				    (vm_address_t *)&fp->f_dev.mount_data,
				    (*fs_ops)->mount_size, TRUE);
		}

		rc = (*(*fs_ops)->open_file)(&fp->f_dev, path, &fp->f_private);
		if (rc == 0)
			break;

		if ((*fs_ops)->mount_size > 0 && fp->f_dev.mount_data != NULL) {
			vm_deallocate(mach_task_self(),
				      (vm_offset_t)fp->f_dev.mount_data,
				      (*fs_ops)->mount_size);
			fp->f_dev.mount_data = NULL;
		}
	}

	if (rc == 0)
		fp->f_ops = *fs_ops;

	return rc;
}
