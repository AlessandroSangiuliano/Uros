/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * partitions.c -- the tables of partitions, read (#967): partitions.h says what for, and
 * what may be believed of a disk.
 *
 * What a GPT must be to hold is what TianoCore's GptLib asks of one, with the bounds that
 * a reader wants who does not allocate: no more than ARRAY_MAX of entries, each no larger
 * than what is read at a time.
 */

#include "partitions.h"

#include <string.h>

#define MBR_SIGNATURE	440		/* of the disk: 4 bytes */
#define MBR_ENTRIES	446		/* 4 of 16 bytes */
#define MBR_MAGIC	510

#define GPT_REVISION	0x00010000u
#define GPT_HEADER_MIN	92u
#define GPT_ENTRY_MIN	128u
#define GPT_NAME_UNITS	36

#define ARRAY_MAX	(1u << 20)	/* bytes of entries: 128 of them are 16 KiB */

/* ---- the disk's bytes ---- */

static uint32_t
le16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static uint32_t
le32(const uint8_t *p)
{
	return le16(p) | le16(p + 2) << 16;
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* Of `n' bytes more, from what it was of those before: 0 for none. */
static uint32_t
crc32(uint32_t crc, const uint8_t *p, uint32_t n)
{
	int	bit;

	crc = ~crc;
	while (n-- > 0) {
		crc ^= *p++;
		for (bit = 0; bit < 8; bit++)
			crc = crc >> 1 ^ (0xedb88320u & -(crc & 1));
	}
	return ~crc;
}

static char *
hex(char *to, uint32_t value, int digits)
{
	while (digits-- > 0)
		*to++ = "0123456789abcdef"[value >> 4 * digits & 15];
	*to = '\0';
	return to;
}

/* The first three fields of a GUID are numbers, and the rest is bytes. */
static void
guid(char *to, const uint8_t *p)
{
	int	i;

	to = hex(to, le32(p), 8);
	*to++ = '-';
	to = hex(to, le16(p + 4), 4);
	*to++ = '-';
	to = hex(to, le16(p + 6), 4);
	*to++ = '-';
	for (i = 8; i < 16; i++) {
		if (i == 10)
			*to++ = '-';
		to = hex(to, p[i], 2);
	}
}

/*
 * A name goes to the log and is what clients ask for, so one that is not text is none:
 * half of a character that takes two units, or a character that a terminal obeys.
 */
static void
name(char *to, const uint8_t *p)
{
	char		*start = to;
	uint32_t	c, second;
	int		i;

	for (i = 0; i < GPT_NAME_UNITS && (c = le16(p + 2 * i)) != 0; i++) {
		if (c >= 0xd800 && c < 0xe000) {
			second = ++i < GPT_NAME_UNITS ? le16(p + 2 * i) : 0;
			if (c >= 0xdc00 || second < 0xdc00 || second >= 0xe000) {
				*start = '\0';
				return;
			}
			c = 0x10000 + ((c - 0xd800) << 10 | (second - 0xdc00));
		}
		if (c < 0x20 || (c >= 0x7f && c < 0xa0) || (c & 0xfffe) == 0xfffe) {
			*start = '\0';
			return;
		}
		if (c < 0x80)
			*to++ = (char)c;
		else if (c < 0x800) {
			*to++ = (char)(0xc0 | c >> 6);
			*to++ = (char)(0x80 | (c & 63));
		} else if (c < 0x10000) {
			*to++ = (char)(0xe0 | c >> 12);
			*to++ = (char)(0x80 | (c >> 6 & 63));
			*to++ = (char)(0x80 | (c & 63));
		} else {
			*to++ = (char)(0xf0 | c >> 18);
			*to++ = (char)(0x80 | (c >> 12 & 63));
			*to++ = (char)(0x80 | (c >> 6 & 63));
			*to++ = (char)(0x80 | (c & 63));
		}
	}
	*to = '\0';
}

/* ---- the partitions of a table that holds ---- */

/*
 * 🔴 NEITHER OF TWO THAT LIE OVER EACH OTHER IS SERVED: a capability for the one would
 * be one for blocks of the other (#711).  One that is refused for something else counts.
 */
static void
refuse_what_overlaps(struct partitions *t)
{
	unsigned int	i, j;

	for (i = 0; i < t->n; i++)
		for (j = i + 1; j < t->n; j++) {
			struct partition	*a = &t->p[i], *b = &t->p[j];
			const uint64_t		first = a->first > b->first ? a->first
									    : b->first;
			const uint64_t		last = a->last < b->last ? a->last
									 : b->last;

			/* The blocks that both have.  One that ends before it starts
			 * has none. */
			if (first > last)
				continue;
			if (a->refused == NULL)
				a->refused = "it lies over another one";
			if (b->refused == NULL)
				b->refused = "it lies over another one";
		}
}

/* ---- GPT ---- */

/* The type of an entry that is not in use, and an identifier that nobody has given. */
static const uint8_t	no_guid[16];

static void
gpt_entry(struct partition *p, const uint8_t *e, unsigned int number,
	  uint64_t first_usable, uint64_t last_usable)
{
	memset(p, 0, sizeof *p);
	p->number = number;
	guid(p->type, e);
	if (memcmp(e + 16, no_guid, sizeof no_guid) != 0)
		guid(p->id, e + 16);
	p->ours = strcmp(p->type, PARTITION_TYPE_UROS) == 0;
	p->first = le64(e + 32);
	p->last = le64(e + 40);
	name(p->name, e + 56);
	if (p->first > p->last)
		p->refused = "it ends before it starts";
	else if (p->first < first_usable || p->last > last_usable)
		p->refused = "it is not where the table says that partitions are";
}

/*
 * The copy whose header is block `at'.  NULL, or why it does not hold: `t' may have some
 * of its partitions then.
 */
static const char *
gpt_copy(const struct partitions_disk *d, struct partitions *t, uint64_t at)
{
	uint8_t			*h = t->room;
	uint64_t		first_usable, last_usable, array;
	uint32_t		header_bytes, header_crc, array_crc, entries, entry_bytes;
	uint32_t		array_bytes, array_blocks, done, some, i, crc = 0;

	t->n = 0;
	if (at >= d->blocks)
		return "the disk has no place for it";
	if (d->read(d->arg, at, h, d->block_bytes) != 0)
		return "the disk did not answer for its header";
	if (memcmp(h, "EFI PART", 8) != 0)
		return "it has no header";
	if (le32(h + 8) != GPT_REVISION)
		return "its header is of a revision that is not known";
	header_bytes = le32(h + 12);
	if (header_bytes < GPT_HEADER_MIN || header_bytes > d->block_bytes)
		return "its header is of a size that no header has";
	header_crc = le32(h + 16);
	memset(h + 16, 0, 4);
	if (crc32(0, h, header_bytes) != header_crc)
		return "its header is not what its checksum was made of";
	if (le64(h + 24) != at)
		return "its header was written for another block";

	first_usable = le64(h + 40);
	last_usable = le64(h + 48);
	array = le64(h + 72);
	entries = le32(h + 80);
	entry_bytes = le32(h + 84);
	array_crc = le32(h + 88);
	if (last_usable >= d->blocks)
		return "it was made for a larger disk";
	/* Over the header of neither copy: blocks 1 and the last. */
	if (first_usable > last_usable || first_usable < 2 ||
	    last_usable == d->blocks - 1)
		return "its partitions would lie over the table";
	if (entry_bytes < GPT_ENTRY_MIN || entry_bytes > PARTITIONS_READ_MAX ||
	    (entry_bytes & (entry_bytes - 1)) != 0)
		return "its entries are of a size that is not read";
	if (entries == 0 || entries > ARRAY_MAX / entry_bytes)
		return "it has no entries, or more than are read";
	array_bytes = entries * entry_bytes;
	array_blocks = (array_bytes + d->block_bytes - 1) / d->block_bytes;
	if (array >= d->blocks || array_blocks > d->blocks - array)
		return "its entries are past the end of the disk";
	if (array == 0 || (array <= at && at < array + array_blocks) ||
	    (array <= last_usable && first_usable < array + array_blocks))
		return "its entries lie over something else";

	/* Taken as they are read, and believed once all of them have been. */
	for (done = 0; done < array_bytes; done += some) {
		some = array_bytes - done;
		if (some > PARTITIONS_READ_MAX)
			some = PARTITIONS_READ_MAX;
		if (d->read(d->arg, array + done / d->block_bytes, t->room,
			    (some + d->block_bytes - 1) & ~(d->block_bytes - 1)) != 0)
			return "the disk did not answer for its entries";
		crc = crc32(crc, t->room, some);
		for (i = 0; i < some; i += entry_bytes) {
			if (memcmp(t->room + i, no_guid, sizeof no_guid) == 0)
				continue;
			if (t->n == PARTITIONS_MAX)
				return "it has more partitions than are read";
			gpt_entry(&t->p[t->n++], t->room + i,
				  (done + i) / entry_bytes + 1, first_usable,
				  last_usable);
		}
	}
	if (crc != array_crc)
		return "its entries are not what their checksum was made of";
	return NULL;
}

static enum partitions_table
gpt(const struct partitions_disk *d, struct partitions *t)
{
	t->wrong[0] = gpt_copy(d, t, 1);
	if (t->wrong[0] != NULL)
		t->wrong[1] = gpt_copy(d, t, d->blocks - 1);
	if (t->wrong[1] != NULL) {
		t->n = 0;
		return PARTITIONS_WRONG;
	}
	refuse_what_overlaps(t);
	return PARTITIONS_GPT;
}

/* ---- MBR ---- */

static void
mbr_entry(struct partition *p, const uint8_t *e, unsigned int number,
	  uint32_t signature, uint64_t blocks)
{
	const uint32_t	type = e[4];
	char		*to;

	memset(p, 0, sizeof *p);
	p->number = number;
	(void)hex(p->type + 2, type, 2);
	p->type[0] = '0';
	p->type[1] = 'x';
	if (signature != 0) {
		to = hex(p->id, signature, 8);
		*to++ = '-';
		(void)hex(to, number, 2);
	}
	p->first = le32(e + 8);
	p->last = p->first + le32(e + 12) - 1;
	if (p->first == 0)
		p->refused = "it lies over the table";
	else if (p->last >= blocks)
		p->refused = "it goes past the end of the disk";
	else if (type == 0x05 || type == 0x0f || type == 0x85)
		p->refused = "it holds others, which are not read";
}

/*
 * Its first block says what table a disk has.  0xee among its types says that it is a GPT,
 * whatever the other three say: they would be the same partitions by another name.
 */
void
partitions_read(const struct partitions_disk *d, struct partitions *t)
{
	const uint8_t	*b = t->room;
	unsigned int	i;

	t->table = PARTITIONS_NONE;
	t->wrong[0] = t->wrong[1] = NULL;
	t->n = 0;
	if (d->block_bytes < 512 || d->block_bytes > PARTITIONS_READ_MAX ||
	    (d->block_bytes & (d->block_bytes - 1)) != 0 || d->blocks == 0 ||
	    d->read(d->arg, 0, t->room, d->block_bytes) != 0) {
		t->table = PARTITIONS_UNREAD;
		return;
	}
	if (b[MBR_MAGIC] != 0x55 || b[MBR_MAGIC + 1] != 0xaa)
		return;
	/* The first block of a file system that has the whole disk may end like that too,
	 * and has code where a table has its entries. */
	for (i = 0; i < 4; i++)
		if ((b[MBR_ENTRIES + 16 * i] & 0x7f) != 0)
			return;
	for (i = 0; i < 4; i++)
		if (b[MBR_ENTRIES + 16 * i + 4] == 0xee) {
			t->table = gpt(d, t);
			return;
		}
	t->table = PARTITIONS_MBR;
	for (i = 0; i < 4; i++) {
		const uint8_t	*e = b + MBR_ENTRIES + 16 * i;

		if (e[4] != 0 && le32(e + 12) != 0)
			mbr_entry(&t->p[t->n++], e, i + 1, le32(b + MBR_SIGNATURE),
				  d->blocks);
	}
	refuse_what_overlaps(t);
}
