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
 * HISTORY
 * $Log: ext2_ffs_compat.h,v $
 * Revision 1.1.2.1  1997/09/26  13:40:23  barbou
 * 	Adapted to support little-endian "ext2" fs on all supported platforms.
 * 	[1997/09/26  13:32:40  barbou]
 *
 * Revision 1.1.1.2  1997/09/26  13:32:40  barbou
 * 	Adapted to support little-endian "ext2" fs on all supported platforms.
 *
 * Revision 1.1.7.1  1997/02/27  09:49:55  bruel
 * 	linux-PA: Changed the location of super block
 * 	depending of the block size.
 * 	[97/02/27            bruel]
 *
 * Revision 1.1.6.2  1997/02/27  09:49:17  bruel
 * 	linux-PA: Changed the location of super block
 * 	depending of the block size.
 * 	[97/02/27            bruel]
 *
 * Revision 1.1.3.1  1995/08/21  19:24:27  devrcs
 * 	Copied from CMU LINUX boot.
 * 	[95/03/21            bernadat]
 *
 * Revision 1.1.2.1  1995/06/30  13:27:35  bernadat
 * 	Copied from CMU LINUX boot.
 * 	[95/03/21            bernadat]
 *
 * Revision 1.1.1.2  1995/06/30  11:59:57  bernadat
 * 	Copied from CMU LINUX boot.
 * 	[95/03/21            bernadat]
 *
 *      Creation
 *      [94/03/10            card]
 */
/*
 * BSD FFS like declarations used to ease porting bootstrap to Linux ext2 fs
 */

#include <device/device_types.h>		/* recnum_t */
#include <stdint.h>

#define	SBSIZE		EXT2_MIN_BLOCK_SIZE	/* Size of superblock */
#define	SBLOCK		((daddr_t) 2)		/* Location of superblock */

#define	NDADDR		EXT2_NDIR_BLOCKS
#define	NIADDR		(EXT2_N_BLOCKS - EXT2_NDIR_BLOCKS)

#define	MAXNAMLEN	255

#define	ROOTINO		EXT2_ROOT_INO

#define	NINDIR(fs)	EXT2_ADDR_PER_BLOCK(fs)

#define	IC_FASTLINK

#define	IFMT		00170000
#define	IFSOCK		0140000
#define	IFLNK		0120000
#define	IFREG		0100000
#define	IFBLK		0060000
#define	IFDIR		0040000
#define	IFCHR		0020000
#define	IFIFO		0010000
#define	ISUID		0004000
#define	ISGID		0002000
#define	ISVTX		0001000

int 	ext2_ino2blk(
		struct ext2_super_block *fs,
		struct ext2_group_desc *gd,
		int ino);

/* The largest size of a file here: an inode's i_size, alone, which has 32 bits. */
#define	EXT2_FILE_MOST	0xffffffffu

/*
 * 🔴 WHERE A BLOCK OF THE FILE SYSTEM BEGINS ON ITS DEVICE, in the device's own blocks: the
 * one place where it is worked out, for every read and write of one (#725).  A block's
 * number has 32 bits, and its place in bytes, which this goes through, has more: in the int
 * that it was worked out in, a block 4 GiB into the file system was its first, and what was
 * written there went over the superblock.  read_fs() refuses a file system any block of
 * which has no recnum_t.
 */
static inline recnum_t
ext2_recnum(daddr_t block, unsigned int block_bytes, unsigned int rec_size)
{
	return (recnum_t)((uint64_t)(uint32_t)block * block_bytes / rec_size);
}

int 	ext2_itoo(
	     struct ext2_super_block *fs,
	     int ino);

int 	ext2_blkoff(
	       struct ext2_super_block *fs,
	       vm_offset_t offset);

int	ext2_lblkno(
		struct ext2_super_block *fs,
		vm_offset_t offset);

typedef	struct	ext2fs_file *ext2fs_file_t;

int	ext2_blksize(
		struct ext2_super_block *fs,
		ext2fs_file_t fp,
		daddr_t file_block);




