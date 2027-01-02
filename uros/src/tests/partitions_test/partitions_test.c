/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * partitions_test.c -- a disk's table of partitions, read on the build machine (#967).
 *
 * A boot shows the tables that our own tools write.  What it does not show is a table that
 * somebody wrote to be believed: so those are written here, one for each thing that
 * partitions.c compares, each wrong in that alone, its checksums made again.
 *
 *   [1]  a sound GPT is read, whatever its blocks and its entries measure
 *   [2]  the second copy is read where the first is wrong in any one way
 *   [3]  a GPT that is wrong in both copies gives no partition, and says why
 *   [4]  an entry that is wrong is refused, and the others are not
 *   [5]  a name is text, or there is none
 *   [6]  an MBR's four entries, and first blocks that are not an MBR
 *   [7]  a disk that does not answer
 *   [8]  many tables made out of sound ones by chance: whatever they are, what is served
 *        is on the disk, apart from the others, and by a name that can be written
 *
 * And of all of them, that nothing is asked of the disk that it does not have.
 *
 *   partitions_test                       all of it
 *   partitions_test --random COUNT SEED   [8] alone, so many and from there
 *   partitions_test --read FILE BYTES     what is on that disk, whose blocks are of BYTES:
 *                                         partitions-check.py asks it beside sfdisk
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "partitions.h"

static int	passed, failed;

static void
arm(const char *name, int ok, const char *wrong)
{
	printf("partitions_test: %s: %s%s\n", name, ok ? "OK" : "WRONG -- ",
	       ok ? "" : wrong);
	if (ok)
		passed++;
	else
		failed++;
}

/* ---- a disk of any size: its two ends are memory, and nothing lies between ---- */

#define END	(96u * 1024)

struct disk {
	struct partitions_disk	d;
	uint8_t			head[END], tail[END];
	uint64_t		deaf[2];	/* blocks that it does not answer for */
	unsigned int		outside;	/* asked of blocks that it does not have */
	unsigned int		asked;		/* blocks */
};

/* Where `block' is, or NULL for one of those between. */
static uint8_t *
at(struct disk *k, uint64_t block)
{
	const uint64_t	n = END / k->d.block_bytes;

	if (block < n)
		return k->head + block * k->d.block_bytes;
	if (k->d.blocks - block <= n)
		return k->tail + END - (k->d.blocks - block) * k->d.block_bytes;
	return NULL;
}

static int
disk_read(void *arg, uint64_t block, void *to, uint32_t bytes)
{
	struct disk	*k = arg;
	const uint32_t	b = k->d.block_bytes;
	uint32_t	i;

	if (bytes == 0 || bytes % b != 0 || bytes > PARTITIONS_READ_MAX ||
	    block >= k->d.blocks || bytes / b > k->d.blocks - block) {
		k->outside++;
		return 1;
	}
	for (i = 0; i < bytes / b; i++) {
		const uint8_t	*from = at(k, block + i);

		k->asked++;
		if (block + i == k->deaf[0] || block + i == k->deaf[1])
			return 1;
		if (from != NULL)
			memcpy((uint8_t *)to + i * b, from, b);
		else
			memset((uint8_t *)to + i * b, 0, b);
	}
	return 0;
}

static void
disk_make(struct disk *k, uint64_t blocks, uint32_t block_bytes)
{
	memset(k, 0, sizeof *k);
	k->d.blocks = blocks;
	k->d.block_bytes = block_bytes;
	k->d.read = disk_read;
	k->d.arg = k;
	k->deaf[0] = k->deaf[1] = UINT64_MAX;
}

/* ---- its table ---- */

static void
put(uint8_t *p, uint64_t value, int bytes)
{
	while (bytes-- > 0) {
		*p++ = (uint8_t)value;
		value >>= 8;
	}
}

static uint64_t
get(const uint8_t *p, int bytes)
{
	uint64_t	v = 0;

	while (bytes-- > 0)
		v = v << 8 | p[bytes];
	return v;
}

/* As it is written in RFC 1952, with a table: not the way of partitions.c. */
static uint32_t
checksum(const uint8_t *p, uint32_t n)
{
	static uint32_t	table[256];
	uint32_t	c, i, k;

	if (table[1] == 0)
		for (i = 0; i < 256; i++) {
			for (c = i, k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
			table[i] = c;
		}
	for (c = 0xffffffffu, i = 0; i < n; i++)
		c = table[(c ^ p[i]) & 0xff] ^ (c >> 8);
	return c ^ 0xffffffffu;
}

/* The fields of a header, by where they are. */
enum { SIGNATURE = 0, REVISION = 8, HEADER_BYTES = 12, HEADER_CRC = 16, MY_LBA = 24,
       OTHER_LBA = 32, FIRST_USABLE = 40, LAST_USABLE = 48, ARRAY = 72, ENTRIES = 80,
       ENTRY_BYTES = 84, ARRAY_CRC = 88 };

struct gpt {
	struct disk	*k;
	uint64_t	header[2];	/* the blocks of the two copies */
	uint64_t	array[2];
	uint32_t	entries, entry_bytes, array_blocks;
};

static uint8_t *
header(struct gpt *g, int copy)
{
	return at(g->k, g->header[copy]);
}

static uint8_t *
entry(struct gpt *g, int copy, uint32_t i)
{
	return at(g->k, g->array[copy]) + i * g->entry_bytes;
}

/* The checksums of what the copy is by now.  Its header's size may be any, and the sum is
 * made of what is there. */
static void
seal(struct gpt *g, int copy)
{
	uint8_t		*h = header(g, copy);
	uint64_t	bytes = get(h + HEADER_BYTES, 4);

	put(h + ARRAY_CRC, checksum(entry(g, copy, 0), g->entries * g->entry_bytes), 4);
	put(h + HEADER_CRC, 0, 4);
	if (bytes > g->k->d.block_bytes)
		bytes = g->k->d.block_bytes;
	put(h + HEADER_CRC, checksum(h, (uint32_t)bytes), 4);
}

static void
protective(struct disk *k)
{
	uint8_t	*e = k->head + 446;

	e[4] = 0xee;
	put(e + 8, 1, 4);
	put(e + 12, k->d.blocks - 1 < 0xffffffffu ? k->d.blocks - 1 : 0xffffffffu, 4);
	put(k->head + 510, 0xaa55, 2);
}

/* A GUID that is known when it is met again: `n' in all of its bytes but the last. */
static void
guid_of(uint8_t *to, uint8_t n)
{
	memset(to, n, 15);
	to[15] = 0x5a;
}

/* PARTITION_TYPE_UROS as a disk has it. */
static const uint8_t	uros[16] = { 0xf7, 0xd6, 0x12, 0x7f, 0x23, 0xa5, 0xbb, 0x48,
				     0xb5, 0x2c, 0x49, 0x02, 0xdb, 0x1c, 0x00, 0x58 };

static void
entry_make(uint8_t *e, const uint8_t *type, uint8_t id, uint64_t first, uint64_t last,
	   const char *name)
{
	int	i;

	memcpy(e, type, 16);
	guid_of(e + 16, id);
	put(e + 32, first, 8);
	put(e + 40, last, 8);
	for (i = 0; i < 36; i++)
		put(e + 56 + 2 * i, *name != '\0' ? (uint8_t)*name++ : 0, 2);
}

static uint64_t	first_block(struct gpt *g) { return g->array[0] + g->array_blocks; }

/* A sound one, of three partitions: entries 1, 2 and 5. */
static void
gpt_make(struct gpt *g, struct disk *k, uint32_t entries, uint32_t entry_bytes)
{
	const uint32_t	b = k->d.block_bytes;
	uint8_t		other[16], *h;
	uint64_t	first;
	int		c;

	g->k = k;
	g->entries = entries;
	g->entry_bytes = entry_bytes;
	g->array_blocks = (entries * entry_bytes + b - 1) / b;
	g->header[0] = 1;
	g->array[0] = 2;
	g->header[1] = k->d.blocks - 1;
	g->array[1] = k->d.blocks - 1 - g->array_blocks;
	first = first_block(g);
	guid_of(other, 0x33);
	protective(k);
	for (c = 0; c < 2; c++) {
		h = header(g, c);
		memcpy(h + SIGNATURE, "EFI PART", 8);
		put(h + REVISION, 0x10000, 4);
		put(h + HEADER_BYTES, 92, 4);
		put(h + MY_LBA, g->header[c], 8);
		put(h + OTHER_LBA, g->header[!c], 8);
		put(h + FIRST_USABLE, first, 8);
		put(h + LAST_USABLE, g->array[1] - 1, 8);
		guid_of(h + 56, 0x99);
		put(h + ARRAY, g->array[c], 8);
		put(h + ENTRIES, entries, 4);
		put(h + ENTRY_BYTES, entry_bytes, 4);
		entry_make(entry(g, c, 0), other, 1, first, first + 9, "boot");
		entry_make(entry(g, c, 1), uros, 2, first + 10, first + 10, "uros");
		entry_make(entry(g, c, 4), uros, 5, first + 11, g->array[1] - 1, "");
		seal(g, c);
	}
}

static struct partitions	t;
static char			said[400];

static const char *const	table_name[] = { "no table", "an MBR", "a GPT", "wrong",
						 "unread" };

static void
read_it(struct disk *k)
{
	k->asked = 0;
	memset(&t, 0xa5, sizeof t);
	partitions_read(&k->d, &t);
	(void)snprintf(said, sizeof said, "%s, %u partitions, \"%s\", \"%s\", %u outside",
		       (unsigned)t.table < 5 ? table_name[t.table] : "?", t.n,
		       t.wrong[0] != NULL ? t.wrong[0] : "",
		       t.wrong[1] != NULL ? t.wrong[1] : "", k->outside);
}

static int
is(const struct partition *p, unsigned int number, uint64_t first, uint64_t last,
   int ours, const char *type, const char *id, const char *name)
{
	return p->refused == NULL && p->number == number && p->first == first &&
	       p->last == last && p->ours == ours && strcmp(p->type, type) == 0 &&
	       strcmp(p->id, id) == 0 && strcmp(p->name, name) == 0;
}

/* The three that gpt_make() wrote, and nothing asked that is not there. */
static int
sound(struct gpt *g)
{
	const uint64_t	first = first_block(g);

	return t.table == PARTITIONS_GPT && t.n == 3 && g->k->outside == 0 &&
	       is(&t.p[0], 1, first, first + 9, 0, "33333333-3333-3333-3333-33333333335a",
		  "01010101-0101-0101-0101-01010101015a", "boot") &&
	       is(&t.p[1], 2, first + 10, first + 10, 1, PARTITION_TYPE_UROS,
		  "02020202-0202-0202-0202-02020202025a", "uros") &&
	       is(&t.p[2], 5, first + 11, g->array[1] - 1, 1, PARTITION_TYPE_UROS,
		  "05050505-0505-0505-0505-05050505055a", "");
}

/* ---- [2] and [3]: what one copy may have wrong ---- */

/* `field' of `bytes' bytes is `value', or what wrong_in() makes of one that is less than 0;
 * or, of no bytes, one bit is turned after the checksums were made. */
static const struct way {
	const char	*what;
	int		field, bytes;
	int64_t		value;
	const char	*why;
} ways[] = {
	{ "no signature", SIGNATURE, 8, 0, "it has no header" },
	{ "a revision of 2.0", REVISION, 4, 0x20000,
	  "its header is of a revision that is not known" },
	{ "a header of 91 bytes", HEADER_BYTES, 4, 91,
	  "its header is of a size that no header has" },
	{ "a header of none", HEADER_BYTES, 4, 0,
	  "its header is of a size that no header has" },
	{ "a header of more than a block", HEADER_BYTES, 4, 8192,
	  "its header is of a size that no header has" },
	{ "a header of 4 GiB", HEADER_BYTES, 4, 0xffffffff,
	  "its header is of a size that no header has" },
	{ "one bit of the header", 60, 0, 0,
	  "its header is not what its checksum was made of" },
	{ "a header of another block's", MY_LBA, 8, 7,
	  "its header was written for another block" },
	{ "a last block that is not there", LAST_USABLE, 8, -1,
	  "it was made for a larger disk" },
	{ "a last block of 2^64 - 1", LAST_USABLE, 8, -2,
	  "it was made for a larger disk" },
	{ "a first block after the last", FIRST_USABLE, 8, -3,
	  "its partitions would lie over the table" },
	{ "a first block that is 0", FIRST_USABLE, 8, 0,
	  "its partitions would lie over the table" },
	{ "a first block that is the first header", FIRST_USABLE, 8, 1,
	  "its partitions would lie over the table" },
	{ "a last block that is the second header", LAST_USABLE, 8, -4,
	  "its partitions would lie over the table" },
	{ "entries of 64 bytes", ENTRY_BYTES, 4, 64,
	  "its entries are of a size that is not read" },
	{ "entries of no bytes", ENTRY_BYTES, 4, 0,
	  "its entries are of a size that is not read" },
	{ "entries of 192 bytes", ENTRY_BYTES, 4, 192,
	  "its entries are of a size that is not read" },
	{ "entries of 8192 bytes", ENTRY_BYTES, 4, 8192,
	  "its entries are of a size that is not read" },
	{ "entries of 2 GiB", ENTRY_BYTES, 4, 0x80000000,
	  "its entries are of a size that is not read" },
	{ "no entries", ENTRIES, 4, 0, "it has no entries, or more than are read" },
	{ "8193 entries", ENTRIES, 4, 8193, "it has no entries, or more than are read" },
	{ "2^25 + 1 entries, whose bytes are 128 in 32 bits", ENTRIES, 4, 0x2000001,
	  "it has no entries, or more than are read" },
	{ "2^32 - 1 entries", ENTRIES, 4, 0xffffffff,
	  "it has no entries, or more than are read" },
	{ "entries past the end", ARRAY, 8, -1, "its entries are past the end of the disk" },
	{ "entries whose last is past the end", ARRAY, 8, -4,
	  "its entries are past the end of the disk" },
	{ "entries at 2^64 - 1", ARRAY, 8, -2, "its entries are past the end of the disk" },
	{ "entries over the first block", ARRAY, 8, 0, "its entries lie over something else" },
	{ "entries over their header", ARRAY, 8, -5, "its entries lie over something else" },
	{ "entries where partitions are", ARRAY, 8, 200,
	  "its entries lie over something else" },
	{ "one bit of the entries", 0, 0, 1,
	  "its entries are not what their checksum was made of" },
};

static void
wrong_in(struct gpt *g, int copy, const struct way *w)
{
	const uint64_t	blocks = g->k->d.blocks;
	uint64_t	v = (uint64_t)w->value;

	if (w->bytes == 0) {
		*(w->value ? entry(g, copy, 3) + 100 : header(g, copy) + w->field) ^= 4;
		return;
	}
	if (w->value < 0)
		v = w->value == -1 ? blocks : w->value == -2 ? UINT64_MAX :
		    w->value == -3 ? get(header(g, copy) + LAST_USABLE, 8) + 1 :
		    w->value == -4 ? blocks - 1 :
		    copy == 0 ? 1 : blocks - g->array_blocks;
	put(header(g, copy) + w->field, v, w->bytes);
	/* seal() makes the sum of the entries that there are. */
	seal(g, copy);
}

static void
wrong_copies(void)
{
	static struct disk	k;
	struct gpt		g;
	char			name[200], why[600];
	unsigned int		i;

	for (i = 0; i < sizeof ways / sizeof ways[0]; i++) {
		disk_make(&k, 1000000, 512);
		gpt_make(&g, &k, 128, 128);
		wrong_in(&g, 0, &ways[i]);
		read_it(&k);
		(void)snprintf(name, sizeof name, "[2] the second copy is read: %s",
			       ways[i].what);
		(void)snprintf(why, sizeof why, "%s", said);
		arm(name, sound(&g) && t.wrong[1] == NULL && t.wrong[0] != NULL &&
		    strcmp(t.wrong[0], ways[i].why) == 0, why);

		wrong_in(&g, 1, &ways[i]);
		read_it(&k);
		(void)snprintf(name, sizeof name, "[3] in both copies: %s", ways[i].what);
		(void)snprintf(why, sizeof why, "%s", said);
		arm(name, t.table == PARTITIONS_WRONG && t.n == 0 && k.outside == 0 &&
		    t.wrong[0] != NULL && strcmp(t.wrong[0], ways[i].why) == 0 &&
		    t.wrong[1] != NULL && strcmp(t.wrong[1], ways[i].why) == 0, why);
	}
}

/* ---- [4] ---- */

/* Entry 3 of the first copy is of [first, last]: whether it is refused, and entry `with'
 * too, and none of the others. */
static void
wrong_entry(const char *what, uint64_t first, uint64_t last, int with, const char *why)
{
	static struct disk	k;
	struct gpt		g;
	char			name[200], text[600];
	int			ok, i;

	disk_make(&k, 1000000, 512);
	gpt_make(&g, &k, 128, 128);
	/* The last of the three has less, so that there is room after it. */
	put(entry(&g, 0, 4) + 40, first_block(&g) + 99, 8);
	entry_make(entry(&g, 0, 2), uros, 3, first, last, "three");
	seal(&g, 0);
	read_it(&k);
	ok = t.table == PARTITIONS_GPT && t.n == 4 && k.outside == 0 && t.wrong[0] == NULL;
	for (i = 0; ok && i < 4; i++) {
		const struct partition	*p = &t.p[i];
		const int		bad = p->number == 3 || (int)p->number == with;

		ok = why == NULL || !bad ? p->refused == NULL :
		     p->refused != NULL && (p->number != 3 || strcmp(p->refused, why) == 0);
	}
	(void)snprintf(name, sizeof name, "[4] an entry %s", what);
	(void)snprintf(text, sizeof text, "%s; refused: %s, %s, %s, %s", said,
		       t.n > 0 && t.p[0].refused ? t.p[0].refused : "-",
		       t.n > 1 && t.p[1].refused ? t.p[1].refused : "-",
		       t.n > 2 && t.p[2].refused ? t.p[2].refused : "-",
		       t.n > 3 && t.p[3].refused ? t.p[3].refused : "-");
	arm(name, ok, text);
}

/* An identifier of zeroes is none: many a tool leaves it so. */
static void
no_identifier(void)
{
	static struct disk	k;
	struct gpt		g;

	disk_make(&k, 1000000, 512);
	gpt_make(&g, &k, 128, 128);
	memset(entry(&g, 0, 1) + 16, 0, 16);
	seal(&g, 0);
	read_it(&k);
	arm("[4] an entry with no identifier is served without one",
	    t.table == PARTITIONS_GPT && t.wrong[0] == NULL && t.n == 3 &&
	    t.p[1].refused == NULL && t.p[1].id[0] == '\0' && t.p[0].id[0] != '\0', said);
}

static void
wrong_entries(void)
{
	const uint64_t	f = 34, l = 1000000 - 34;	/* of what may be used */

	wrong_entry("that is sound", f + 100, f + 200, 0, NULL);
	wrong_entry("of the last block that there is", l, l, 0, NULL);
	wrong_entry("that ends before it starts", f + 200, f + 199, 0,
		    "it ends before it starts");
	wrong_entry("that ends before it starts, around others", f + 200, f + 5, 0,
		    "it ends before it starts");
	wrong_entry("whose first is the table", f - 1, f - 1, 0,
		    "it is not where the table says that partitions are");
	wrong_entry("whose last is the second copy", l, l + 1, 0,
		    "it is not where the table says that partitions are");
	wrong_entry("past the end of the disk", 1000000, 1000010, 0,
		    "it is not where the table says that partitions are");
	wrong_entry("of 2^64 - 1 blocks", l, UINT64_MAX, 0,
		    "it is not where the table says that partitions are");
	wrong_entry("over the end of another", f + 99, f + 200, 5,
		    "it lies over another one");
	wrong_entry("inside another", f + 50, f + 60, 5, "it lies over another one");
	wrong_entry("of the one block of another", f + 10, f + 10, 2,
		    "it lies over another one");
}

static void
how_many(void)
{
	static struct disk	k;
	struct gpt		g;
	uint32_t		n, i;
	int			c;

	for (n = PARTITIONS_MAX; n <= PARTITIONS_MAX + 1; n++) {
		disk_make(&k, 1000000, 512);
		gpt_make(&g, &k, 256, 128);
		for (c = 0; c < 2; c++) {
			for (i = 0; i < 256; i++)
				if (i < n)
					entry_make(entry(&g, c, i), uros, (uint8_t)i,
						   first_block(&g) + i,
						   first_block(&g) + i, "");
			seal(&g, c);
		}
		read_it(&k);
		if (n == PARTITIONS_MAX)
			arm("[4] 128 partitions of 256 entries are read",
			    t.table == PARTITIONS_GPT && t.n == n &&
			    t.p[n - 1].refused == NULL && t.p[n - 1].number == n, said);
		else
			arm("[4] of 129 none is",
			    t.table == PARTITIONS_WRONG && t.n == 0 &&
			    strcmp(t.wrong[0], "it has more partitions than are read")
			    == 0, said);
	}
}

/* ---- [5] ---- */

/* Of entry 32, the last of those that are read together: past its name is past the memory. */
static void
one_name(const char *what, const uint16_t *units, int n, const char *want)
{
	static struct disk	k;
	struct gpt		g;
	char			name[200], text[600];
	int			i;

	disk_make(&k, 1000000, 512);
	gpt_make(&g, &k, 128, 128);
	/* The last of the three has less, so that there is room after it. */
	put(entry(&g, 0, 4) + 40, first_block(&g) + 99, 8);
	entry_make(entry(&g, 0, 31), uros, 32, first_block(&g) + 100, first_block(&g) + 100,
		   "");
	for (i = 0; i < n; i++)
		put(entry(&g, 0, 31) + 56 + 2 * i, units[i], 2);
	seal(&g, 0);
	read_it(&k);
	(void)snprintf(name, sizeof name, "[5] a name %s", what);
	(void)snprintf(text, sizeof text, "%s, \"%s\"", said, t.n > 3 ? t.p[3].name : "");
	arm(name, t.table == PARTITIONS_GPT && t.wrong[0] == NULL && t.n == 4 &&
	    t.p[3].refused == NULL && strcmp(t.p[3].name, want) == 0, text);
}

static void
names(void)
{
	static const uint16_t	accents[] = { 'c', 'i', 't', 't', 0xe0, 0x20ac },
				two[] = { 0xd83d, 0xdc31, '!' },
				after[] = { 'a', 0, 0x1b, 'b' },
				escape[] = { 'a', 0x1b, '[', '2', 'J' },
				newline[] = { 'a', '\n', 'b' }, del[] = { 0x7f },
				c1[] = { 0x9b, '2', 'J' }, first[] = { 'a', 0xd83d },
				second[] = { 0xdc31, 'a' }, twice[] = { 0xd83d, 0xd83d },
				seconds[] = { 0xdc31, 0xdc31 },
				none[] = { 'a', 0xffff };
	uint16_t		full[36], last[36];
	char			want[109];
	int			i;

	for (i = 0; i < 36; i++) {
		full[i] = 0x4e00;
		last[i] = 'x';
		memcpy(want + 3 * i, "\xe4\xb8\x80", 4);
	}
	last[35] = 0xd83d;
#define NAME(what, units, want)	one_name(what, units, sizeof units / 2, want)
	NAME("of letters with accents, and a sign of three bytes", accents,
	     "citt\xc3\xa0\xe2\x82\xac");
	NAME("with a character of two units", two, "\xf0\x9f\x90\xb1!");
	NAME("that ends before what is after it", after, "a");
	NAME("of 36 units and no end, three bytes each", full, want);
	NAME("that a terminal obeys", escape, "");
	NAME("of two lines", newline, "");
	NAME("that rubs out", del, "");
	NAME("with an escape of one unit", c1, "");
	NAME("with the first half of a character", first, "");
	NAME("with the second half of one", second, "");
	NAME("with the first half twice", twice, "");
	NAME("with the second half twice", seconds, "");
	NAME("with the first half where it ends", last, "");
	NAME("with a unit that is no character", none, "");
}

/* ---- [6] ---- */

static void
mbr_entry(struct disk *k, int i, uint8_t type, uint32_t first, uint32_t blocks)
{
	uint8_t	*e = k->head + 446 + 16 * i;

	e[4] = type;
	put(e + 8, first, 4);
	put(e + 12, blocks, 4);
	put(k->head + 510, 0xaa55, 2);
}

static int
refused(unsigned int i, const char *why)
{
	return t.p[i].refused != NULL && strcmp(t.p[i].refused, why) == 0;
}

static void
mbr(void)
{
	static struct disk	k;
	struct gpt		g;

	disk_make(&k, 1000000, 512);
	put(k.head + 440, 0x1a2b3c4d, 4);
	k.head[446] = 0x80;		/* the one that is started */
	mbr_entry(&k, 0, 0x83, 2048, 2000);
	mbr_entry(&k, 1, 0x07, 4048, 1000000 - 4048);
	mbr_entry(&k, 2, 0x00, 3000, 100);	/* of no type: an entry not in use */
	mbr_entry(&k, 3, 0x83, 3000, 0);	/* of no blocks */
	read_it(&k);
	arm("[6] two partitions of an MBR", t.table == PARTITIONS_MBR && t.n == 2 &&
	    k.outside == 0 && k.asked == 1 &&
	    is(&t.p[0], 1, 2048, 4047, 0, "0x83", "1a2b3c4d-01", "") &&
	    is(&t.p[1], 2, 4048, 999999, 0, "0x07", "1a2b3c4d-02", ""), said);

	put(k.head + 440, 0, 4);
	read_it(&k);
	arm("[6] a disk with no signature, whose partitions have no identifier",
	    t.table == PARTITIONS_MBR && t.n == 2 && t.p[0].id[0] == '\0', said);

	disk_make(&k, 10000, 512);
	mbr_entry(&k, 0, 0x83, 0, 100);
	mbr_entry(&k, 1, 0x83, 9000, 2000);
	mbr_entry(&k, 2, 0x05, 200, 100);
	mbr_entry(&k, 3, 0x83, 500, 100);
	read_it(&k);
	arm("[6] entries over the table, past the end, and that hold others",
	    t.table == PARTITIONS_MBR && t.n == 4 &&
	    refused(0, "it lies over the table") &&
	    refused(1, "it goes past the end of the disk") &&
	    refused(2, "it holds others, which are not read") &&
	    t.p[3].refused == NULL, said);

	disk_make(&k, 0xffffffff, 512);
	mbr_entry(&k, 0, 0x83, 0xfffff000u, 0x2000);
	mbr_entry(&k, 1, 0x83, 0xffffffffu, 0xffffffffu);
	mbr_entry(&k, 2, 0x83, 0x100, 1);
	read_it(&k);
	arm("[6] an end past 2^32 is not one near 0",
	    t.table == PARTITIONS_MBR && t.n == 3 &&
	    refused(0, "it goes past the end of the disk") &&
	    refused(1, "it goes past the end of the disk") && t.p[2].refused == NULL,
	    said);

	disk_make(&k, 10000, 512);
	mbr_entry(&k, 0, 0x07, 2048, 4000);
	mbr_entry(&k, 1, 0x83, 4000, 1000);
	mbr_entry(&k, 2, 0x83, 7000, 1000);
	read_it(&k);
	arm("[6] one over another system's: neither",
	    t.table == PARTITIONS_MBR && t.n == 3 &&
	    refused(0, "it lies over another one") &&
	    refused(1, "it lies over another one") && t.p[2].refused == NULL, said);

	disk_make(&k, 10000, 512);
	read_it(&k);
	arm("[6] a disk of zeroes has no table", t.table == PARTITIONS_NONE && t.n == 0,
	    said);
	/* A file system's first block, with its code where a table has its entries. */
	memset(k.head + 3, 0xf4, 507);
	put(k.head + 510, 0xaa55, 2);
	read_it(&k);
	arm("[6] nor has one whose first block is a file system's",
	    t.table == PARTITIONS_NONE && t.n == 0, said);

	/* A GPT whose first block says other partitions beside it. */
	disk_make(&k, 1000000, 512);
	gpt_make(&g, &k, 128, 128);
	mbr_entry(&k, 1, 0x83, 5000, 100);
	read_it(&k);
	arm("[6] beside a GPT an MBR's entries are nothing", sound(&g), said);
	memset(header(&g, 0), 0, 512);
	memset(header(&g, 1), 0, 512);
	read_it(&k);
	arm("[6] nor where the GPT is gone", t.table == PARTITIONS_WRONG && t.n == 0, said);

	/* And a GPT that the first block says nothing of is none. */
	disk_make(&k, 1000000, 512);
	gpt_make(&g, &k, 128, 128);
	memset(k.head, 0, 512);
	read_it(&k);
	arm("[6] a GPT that the first block does not speak of is none",
	    t.table == PARTITIONS_NONE && t.n == 0, said);
}

/* ---- [7] ---- */

static void
deaf(void)
{
	static struct disk	k;
	struct gpt		g;
	static const uint32_t	odd[] = { 0, 256, 520, 8192, 0x80000000u };
	unsigned int		i;
	int			ok = 1;

	disk_make(&k, 1000000, 512);
	gpt_make(&g, &k, 128, 128);
	k.deaf[0] = 0;
	read_it(&k);
	arm("[7] no answer for the first block", t.table == PARTITIONS_UNREAD && t.n == 0,
	    said);
	k.deaf[0] = 1;
	read_it(&k);
	arm("[7] none for the first header", sound(&g) &&
	    strcmp(t.wrong[0], "the disk did not answer for its header") == 0, said);
	k.deaf[0] = 33;
	read_it(&k);
	arm("[7] none for the last of the first entries", sound(&g) &&
	    strcmp(t.wrong[0], "the disk did not answer for its entries") == 0, said);
	k.deaf[1] = 999999;
	read_it(&k);
	arm("[7] nor for the second header", t.table == PARTITIONS_WRONG && t.n == 0 &&
	    strcmp(t.wrong[1], "the disk did not answer for its header") == 0, said);

	for (i = 0; i < sizeof odd / sizeof odd[0]; i++) {
		disk_make(&k, 1000, 512);
		k.d.block_bytes = odd[i];
		read_it(&k);
		ok = ok && t.table == PARTITIONS_UNREAD && t.n == 0 && k.outside == 0;
	}
	disk_make(&k, 0, 512);
	read_it(&k);
	arm("[7] blocks of no size that is read, and a disk of none", ok &&
	    t.table == PARTITIONS_UNREAD && k.outside == 0, said);

	/* A disk with room for a part of a table: whatever it says, nothing past it. */
	for (ok = 1, i = 1; i < 200; i++) {
		disk_make(&k, i, 512);
		protective(&k);
		if (i > 1) {
			g.k = &k;
			g.entries = 128;
			g.entry_bytes = 128;
			memcpy(k.head + 512, "EFI PART", 8);
			put(k.head + 512 + REVISION, 0x10000, 4);
			put(k.head + 512 + HEADER_BYTES, 92, 4);
			put(k.head + 512 + MY_LBA, 1, 8);
			put(k.head + 512 + FIRST_USABLE, 34, 8);
			put(k.head + 512 + LAST_USABLE, i - 2, 8);
			put(k.head + 512 + ARRAY, 2, 8);
			put(k.head + 512 + ENTRIES, 128, 4);
			put(k.head + 512 + ENTRY_BYTES, 128, 4);
			put(k.head + 512 + ARRAY_CRC, 0xab54d286u, 4);
			put(k.head + 512 + HEADER_CRC, checksum(k.head + 512, 92), 4);
		}
		read_it(&k);
		if (k.outside != 0 || t.n != 0 ||
		    (t.table == PARTITIONS_GPT) != (i >= 36)) {
			ok = 0;
			break;
		}
	}
	(void)snprintf(said + strlen(said), sizeof said - strlen(said), ", of %u blocks", i);
	arm("[7] disks of 1 to 199 blocks", ok, said);
}

/* ---- [8] ---- */

static uint64_t	seed;

static uint64_t
chance(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed;
}

/* A number that somebody would try. */
static uint64_t
number(struct disk *k)
{
	static const uint64_t	n[] = { 0, 1, 2, 3, 33, 34, 91, 92, 127, 128, 129, 255, 256,
					511, 512, 513, 4096, 8192, 0xffff, 0x10000,
					0x1ffffff, 0x2000000, 0x7fffffff, 0x80000000u,
					0xffffffffu, 0x100000000u, INT64_MAX, UINT64_MAX };

	switch (chance() % 4) {
	case 0:
		return chance() >> chance() % 64;
	case 1:
		return k->d.blocks - 40 + chance() % 48;
	case 2:
		return chance() % 300;
	default:
		return n[chance() % (sizeof n / sizeof n[0])];
	}
}

static int
text(const char *s, size_t most)
{
	const char	*end = memchr(s, '\0', most);

	for (; end != NULL && s < end; s++)
		if ((uint8_t)*s < 0x20 || *s == 0x7f)
			return 0;
	return end != NULL;
}

/* What must be so of any answer: NULL, or what is not. */
static const char *
holds(struct disk *k)
{
	unsigned int	i, j;

	if (k->outside != 0)
		return "the disk was asked for what it does not have";
	if ((unsigned)t.table > PARTITIONS_UNREAD || t.n > PARTITIONS_MAX)
		return "it is no answer";
	if (t.n != 0 && t.table != PARTITIONS_MBR && t.table != PARTITIONS_GPT)
		return "there are partitions of no table";
	if (t.table == PARTITIONS_WRONG && (t.wrong[0] == NULL || t.wrong[1] == NULL))
		return "a table is wrong for no reason";
	if (t.table == PARTITIONS_GPT && t.wrong[0] != NULL && t.wrong[1] != NULL)
		return "a table is read that does not hold";
	for (i = 0; i < t.n; i++) {
		const struct partition	*p = &t.p[i];

		if (!text(p->type, sizeof p->type) || !text(p->id, sizeof p->id) ||
		    !text(p->name, sizeof p->name))
			return "a name is not one";
		if (p->refused != NULL)
			continue;
		if (p->first == 0 || p->first > p->last || p->last >= k->d.blocks)
			return "a partition is served that is not on the disk";
		if (p->ours != (strcmp(p->type, PARTITION_TYPE_UROS) == 0))
			return "a partition is taken for ours";
		for (j = 0; j < i; j++)
			if (t.p[j].refused == NULL && t.p[j].first <= p->last &&
			    p->first <= t.p[j].last)
				return "two are served that lie over each other";
	}
	return NULL;
}

static void
made_by_chance(unsigned long count, uint64_t from)
{
	static const uint32_t	sizes[] = { 512, 512, 1024, 2048, 4096 };
	static struct disk	k;
	struct gpt		g;
	char			name[160], what[700];
	const char		*wrong = NULL;
	unsigned long		i, read_as[5] = { 0 }, second = 0, entries_refused = 0;
	int			changes, c;

	for (i = 0; i < count && wrong == NULL; i++) {
		seed = from + i * 0x9e3779b97f4a7c15u;
		if (seed == 0)
			seed = 1;
		(void)chance();
		disk_make(&k, 200 + chance() % 5000, sizes[chance() % 5]);
		if (chance() % 8 == 0)
			k.d.blocks = UINT64_MAX - chance() % 3;
		if (chance() % 4 == 0) {
			for (c = 0; c < 4; c++)
				mbr_entry(&k, c, (uint8_t)chance(), (uint32_t)number(&k),
					  (uint32_t)number(&k));
			if (chance() % 2)
				k.head[chance() % 512] = (uint8_t)chance();
		} else {
			gpt_make(&g, &k, 8u << chance() % 2, 128u << chance() % 3);
			for (changes = 1 + (int)(chance() % 6); changes > 0; changes--) {
				c = (int)(chance() % 2);
				switch (chance() % 4) {
				case 0:		/* a field of the header */
					put(header(&g, c) + 8 * (chance() % 11),
					    number(&k), chance() % 2 ? 8 : 4);
					break;
				case 1:		/* where an entry is */
					put(entry(&g, c, (uint32_t)(chance() % g.entries))
					    + 32 + 8 * (chance() % 2), number(&k), 8);
					break;
				case 2:		/* any of its bytes */
					entry(&g, c, (uint32_t)(chance() % g.entries))
					    [chance() % 128] = (uint8_t)chance();
					break;
				default:	/* any byte there is */
					(chance() % 2 ? k.head : k.tail)[chance() % END] =
					    (uint8_t)chance();
				}
				/* Nearly always the sums are made again, or nothing
				 * would get past them. */
				if (chance() % 16 != 0)
					seal(&g, c);
			}
		}
		read_it(&k);
		wrong = holds(&k);
		if (wrong != NULL)
			break;
		read_as[t.table]++;
		if (t.table == PARTITIONS_GPT && t.wrong[0] != NULL)
			second++;
		for (c = 0; c < (int)t.n; c++)
			entries_refused += t.p[c].refused != NULL;
	}
	(void)snprintf(name, sizeof name, "[8] %lu tables by chance, from %" PRIu64
		       ": %lu none, %lu MBR, %lu GPT, %lu of them by their second copy, "
		       "%lu wrong, %lu entries refused", i, from, read_as[0], read_as[1],
		       read_as[2], second, read_as[3], entries_refused);
	(void)snprintf(what, sizeof what, "table %lu: %s: %s", i,
		       wrong != NULL ? wrong : "", said);
	/* And it asked: chance has not left any of the answers out. */
	arm(name, wrong == NULL && read_as[PARTITIONS_MBR] != 0 && second != 0 &&
	    read_as[PARTITIONS_WRONG] != 0 && read_as[PARTITIONS_GPT] > second &&
	    entries_refused != 0, what);
}

/* ---- a file ---- */

static int
file_read(void *arg, uint64_t block, void *to, uint32_t bytes)
{
	FILE		*f = ((void **)arg)[0];
	const uint32_t	b = *(uint32_t *)((void **)arg)[1];

	return fseeko(f, (off_t)(block * b), SEEK_SET) != 0 ||
	       fread(to, 1, bytes, f) != bytes;
}

static int
read_file(const char *path, const char *bytes)
{
	uint32_t		b = (uint32_t)strtoul(bytes, NULL, 0);
	FILE			*f = fopen(path, "rb");
	void			*arg[2] = { f, &b };
	struct partitions_disk	d = { 0, b, file_read, arg };
	unsigned int		i;

	if (f == NULL || b == 0 || fseeko(f, 0, SEEK_END) != 0) {
		fprintf(stderr, "partitions_test: %s cannot be read\n", path);
		return 2;
	}
	d.blocks = (uint64_t)ftello(f) / b;
	partitions_read(&d, &t);
	printf("%s\n", table_name[t.table]);
	for (i = 0; i < 2; i++)
		if (t.wrong[i] != NULL)
			printf("copy %u: %s\n", i + 1, t.wrong[i]);
	for (i = 0; i < t.n; i++)
		printf("%u %" PRIu64 " %" PRIu64 " %s %s %s \"%s\"%s%s\n", t.p[i].number,
		       t.p[i].first, t.p[i].last, t.p[i].type,
		       t.p[i].id[0] != '\0' ? t.p[i].id : "-",
		       t.p[i].ours ? "ours" : "another's", t.p[i].name,
		       t.p[i].refused != NULL ? " refused: " : "",
		       t.p[i].refused != NULL ? t.p[i].refused : "");
	(void)fclose(f);
	return 0;
}

int
main(int argc, char **argv)
{
	static const struct { uint32_t bytes, entries, each; uint64_t blocks; } sizes[] = {
		{ 512, 128, 128, 1000000 }, { 512, 8, 128, 200 }, { 512, 256, 128, 2000 },
		{ 512, 16, 4096, 2000 }, { 1024, 128, 256, 3000 }, { 4096, 128, 128, 5000 },
		{ 4096, 12, 128, 100 }, { 512, 128, 128, UINT64_MAX },
	};
	static struct disk	k;
	struct gpt		g;
	char			name[160];
	unsigned int		i;

	if (argc == 4 && strcmp(argv[1], "--read") == 0)
		return read_file(argv[2], argv[3]);
	printf("partitions_test: a disk's partitions, by its table, %u-bit build\n",
	       (unsigned)(sizeof(void *) * 8));
	if (argc == 4 && strcmp(argv[1], "--random") == 0) {
		made_by_chance(strtoul(argv[2], NULL, 0), strtoull(argv[3], NULL, 0));
	} else {
		for (i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
			disk_make(&k, sizes[i].blocks, sizes[i].bytes);
			gpt_make(&g, &k, sizes[i].entries, sizes[i].each);
			read_it(&k);
			(void)snprintf(name, sizeof name, "[1] a sound GPT, %u entries of "
				       "%u bytes, blocks of %u, %" PRIu64 " of them",
				       sizes[i].entries, sizes[i].each, sizes[i].bytes,
				       sizes[i].blocks);
			/* The first block, a header, and the entries: once each. */
			arm(name, sound(&g) && t.wrong[0] == NULL &&
			    k.asked == 2 + g.array_blocks, said);
		}
		wrong_copies();
		wrong_entries();
		no_identifier();
		how_many();
		names();
		mbr();
		deaf();
		made_by_chance(20000, 967);
	}
	printf("partitions_test: %d of %d arms passed%s\n", passed, passed + failed,
	       failed == 0 ? "" : " -- WRONG");
	return failed != 0;
}
