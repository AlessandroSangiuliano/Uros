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
 * OLD HISTORY
 * Revision 2.6  93/05/10  19:40:28  rvb
 * 	Changed "" includes to <>
 * 	[93/04/30            mrt]
 * 
 * Revision 2.5  93/05/10  17:44:51  rvb
 * 	Include files specified with quotes dont work properly
 * 	when the C file in in the master directory but the
 * 	include file is in the shadow directory. Change to
 * 	using angle brackets.
 * 	Ian Dall <DALL@hfrd.dsto.gov.au>	4/28/93
 * 	[93/05/10  13:15:57  rvb]
 * 
 * Revision 2.4  92/02/23  22:25:47  elf
 * 	Added macros for raw (unstructured) devices.
 * 	[92/02/22  18:53:33  af]
 * 
 * 	Added defs for remove_file_direct(), exported.
 * 	[92/02/19  17:31:35  af]
 * 
 * Revision 2.3  92/01/14  16:43:23  rpd
 * 	Changed <mach/mach.h> to <mach.h>.
 * 	[92/01/07  13:43:43  rpd]
 * 
 * Revision 2.2  92/01/03  19:57:19  dbg
 * 	Make file_direct self-contained: add the few fields needed from
 * 	the superblock.
 * 	[91/10/17            dbg]
 * 
 * 	Add close_file to free storage.
 * 	[91/09/25            dbg]
 * 
 * 	Move outside of kernel.
 * 	[91/09/04            dbg]
 * 
 * Revision 2.6  91/08/28  11:09:46  jsb
 * 	Added struct file_direct and associated functions.
 * 	[91/08/19            rpd]
 * 
 * Revision 2.5  91/05/18  14:28:52  rpd
 * 	Added f_lock.
 * 	[91/04/03            rpd]
 * 
 * Revision 2.4  91/05/14  15:23:08  mrt
 * 	Correcting copyright
 * 
 * Revision 2.3  91/02/05  17:01:33  mrt
 * 	Changed to new copyright
 * 	[91/01/28  14:54:57  mrt]
 * 
 * Revision 2.2  90/08/27  21:45:45  dbg
 * 	Re-create as boot_ufs/file_io.h.
 * 	[90/07/18            dbg]
 * 
 * 	Add table containing number of blocks mapped by each level of
 * 	indirect block.
 * 	[90/07/17            dbg]
 * 
 * 	Declare error codes.
 * 	[90/07/16            dbg]
 * 
 * Revision 2.3  90/06/02  14:45:38  rpd
 * 	Converted to new IPC.
 * 	[90/03/26  21:31:55  rpd]
 * 
 * Revision 2.2  89/09/08  11:22:21  dbg
 * 	Put device_port and superblock pointer into inode.
 * 	Rename structure to 'struct file'.
 * 	[89/08/24            dbg]
 * 
 * 	Version that reads the disk instead of mapping it.
 * 	[89/07/17            dbg]
 * 
 * 26-Oct-88  David Golub (dbg) at Carnegie-Mellon University
 *	Created.
 */

#ifndef	_EXT2FS_H_
#define	_EXT2FS_H_

/*
 * EXT2FS entry points and structure definitions
 */

#include <string.h>
#include <types.h>
#include <pthread.h>	/* #384: ext2_vnode v_lock */
#include <ext2fs/defs.h>
#include <ext2fs/ext2_fs.h>
#include <mach.h>
#include <ext2fs/ext2_ffs_compat.h>
#include <device/device_types.h>
#include <file_system.h>

/*
 * Exported routines.
 */

extern void ext2_dirent_selftest(unsigned int *, unsigned int *); /* #599 */
extern void ext2_blockio_selftest(unsigned int *, unsigned int *); /* #599 */
extern int ext2fs_open_file(struct device *, const char *, fs_private_t *);
extern int ext2fs_open_file_into(struct device *, const char *,
				 fs_private_t *, struct ext2fs_file *);
extern void ext2fs_clone_file(struct ext2fs_file *dst,
			      const struct ext2fs_file *src);
extern struct ext2_vnode *ext2fs_file_vnode(fs_private_t);
extern void ext2fs_close_file(fs_private_t);
extern int ext2fs_read_file(fs_private_t, vm_offset_t, vm_offset_t, vm_size_t);
extern int ext2fs_write_file(fs_private_t, vm_offset_t, vm_offset_t, vm_size_t);
extern int ext2fs_sync(fs_private_t);
extern int ext2fs_flush_metadata(fs_private_t);

/* #965: blocks between the disk and the page cache's slots, many at a time
 * (page_cache.h): what the cache's fills do, and ext_server's writeback. */
struct page_cache_move;
extern void ext2fs_move_blocks(struct device *, int write,
			       struct page_cache_move *, unsigned int);

/* #912: the inode cache of the mount of a device -- its counts, and one
 * inode read on a handle of its own, for ext_server's check of it. */
extern int ext2fs_icache_counts(struct device *, unsigned long *hits,
				unsigned long *misses, unsigned long *reads,
				unsigned int *sets);
extern int ext2fs_icache_read(struct device *, ino_t);

/* #912: an inode as read_inode reads it on a miss of the inode cache, with
 * the inode-table block that holds it; the inode an open file is; and whether
 * a flush of several items goes out as one batch -- for ext_server's check
 * that every write of an inode-table block reaches the page cache. */
extern int ext2fs_itable_peek(struct device *, ino_t, struct ext2_inode *,
			      daddr_t *);
extern ino_t ext2fs_file_ino(fs_private_t);
extern int ext2fs_flush_batches(struct device *);

/* #284: mark the volume cleanly unmounted (set EXT2_VALID_FS + flush sb). */
extern int ext2fs_mark_clean_dev(struct device *dev);

/* Writable namespace (#264). */
extern int ext2fs_create(struct device *dev, const char *path, int mode);
extern int ext2fs_unlink(struct device *dev, const char *path);
extern int ext2fs_rename(struct device *dev, const char *oldpath,
			 const char *newpath);
extern int ext2fs_mkdir(struct device *dev, const char *path, int mode);
extern int ext2fs_rmdir(struct device *dev, const char *path);
extern int ext2fs_truncate_file(fs_private_t private, vm_size_t length);
extern int ext2fs_readdir(fs_private_t private, struct fs_dirent *out,
			  unsigned int max, unsigned int *out_count);
/* #996: the same, from the entry after the first `skip'. */
extern int ext2fs_readdir_from(fs_private_t private, unsigned int skip,
			       struct fs_dirent *out, unsigned int max,
			       unsigned int *out_count);
extern size_t ext2fs_file_size(fs_private_t);
extern int ext2fs_is_dirty(fs_private_t);
extern boolean_t ext2fs_file_is_directory(fs_private_t);
extern boolean_t ext2fs_file_is_executable(fs_private_t);


/*
 * Shared vnode — one per unique inode, refcounted.
 * All openers of the same file share the same vnode, so changes
 * (size, blocks, dirty flags) are immediately visible to all.
 *
 * #384: v_lock serializes every reader/mutator of the shared inode's
 * block map (block_map walk, write-extend, truncate, metadata flush).
 * The library was inherited from the single-threaded boot loader with
 * its mutexes stubbed to no-ops, but ext_server drives it from many
 * threads: concurrent O_TRUNC writers on one file freed and re-allocated
 * the shared block map under running walkers, which then read re-used
 * DATA blocks as indirect tables (the 0x04040404-stride writeback storm).
 * v_gen is bumped on every block-map mutation so each handle can
 * invalidate its private indirect-block cache (f_blk[]) before reuse.
 */
struct ext2_vnode {
	int			v_refcount;	/* active openers */
	ino_t			v_ino;		/* inode number */
	pthread_mutex_t		v_lock;		/* #384: block map / inode */
	unsigned int		v_gen;		/* #384: block-map generation */
	struct ext2_inode	v_ic;		/* shared in-core inode */
	vm_offset_t		v_inode_blk;	/* cached raw inode block */
	vm_size_t		v_inode_blk_size;
	int			v_inode_dirty;	/* inode needs writeback */
	int			v_gd_dirty;	/* group descriptors dirty */
	int			v_super_dirty;	/* superblock dirty */
};

/*
 * In-core open file (per-opener state).
 * Points to a shared vnode for the inode data.
 */
struct ext2fs_file {
	struct device		f_dev;		/* device */
	struct ext2_super_block*f_fs;		/* pointer to super-block */
	struct ext2_group_desc*	f_gd;		/* pointer to group
						   descriptors */
	vm_size_t		f_gd_size;	/* size of group descriptors */
	ino_t			f_ino;		/* inode number (path walk) */
	struct ext2_vnode	*f_vnode;	/* shared vnode (NULL during walk) */
	struct ext2_inode	*f_ic;		/* -> vnode v_ic or f_ic_scratch */
	struct ext2_inode	f_ic_scratch;	/* temp inode for path walk */
	int			f_nindir[NIADDR+1];
						/* number of blocks mapped by
						   indirect block at level i */
	vm_offset_t		f_blk[NIADDR];	/* buffer for indirect block at
						   level i */
	vm_size_t		f_blksize[NIADDR];
						/* size of buffer */
	daddr_t			f_blkno[NIADDR];
						/* disk address of block in
						   buffer */
	daddr_t			f_ra_last_block;/* last logical block read (readahead) */
	unsigned int		f_gen;		/* #384: v_gen this handle's
						   f_blk[] caches match */
};

#define file_is_structured(_fp_)	((_fp_)->f_fs != 0)

/*
 * In-core open file, with in-core block map.
 */
struct file_direct {
	mach_port_t	fd_dev;		/* port to device */
	daddr_t *	fd_blocks;	/* array of disk block addresses */
	long		fd_size;	/* number of blocks in the array */
	long		fd_bsize;	/* disk block size */
	long		fd_bshift;	/* log2(fd_bsize) */
	long		fd_fsbtodb;	/* log2(fd_bsize / disk sector size) */
};

#define	file_is_device(_fd_)		((_fd_)->fd_blocks == 0)

/* Little-endian machines */
#define cpu_to_le32(x)	(x)
#define le32_to_cpu(x)	(x)
#define cpu_to_le16(x)	(x)
#define le16_to_cpu(x)	(x)

#endif	/* _EXT2FS_H_ */
