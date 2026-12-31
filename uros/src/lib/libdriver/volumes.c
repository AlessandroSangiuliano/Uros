/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * volumes.c -- what may be opened of a module's disks (#967): the whole of each, and its
 * partitions, by names that say what they are.
 *
 * A volume is some blocks of a disk, a port to open them at, and names in the name server.
 * Who opens one is given a window on those blocks, by disk.c: so a partition is served as
 * its disk is, and all that differs is two numbers, the names, and the capability.
 *
 * 🔑 THE NAMES COME OUT OF THE DISK'S TABLE, and of nothing that is in a partition: no file
 * system is read here.  They say which partition it is and not in what order it was met,
 * which with a driver for each controller is whoever starts first.  They are:
 *
 *	part:NAME		the name that a GPT has for it
 *	partuuid:ID		its identifier
 *	serial:SERIAL/2		the disk's serial number and the entry's
 *	ahci_disks@00:05.0/1/2	its place: this task, the disk, the entry
 *
 * and a disk's own are the last two without the entry.
 *
 * 🔴 A NAME THAT TWO OF THEM HAVE IS NEITHER'S (#915): it would be a choice, made by who
 * comes first.  Between two tasks it is made so all the same, by the name server, and the
 * second says it: who must not be mistaken goes by the identifier.
 *
 * All of this is the control thread's, as the making of windows is, so nothing is locked.
 * It sleeps here for the disk while a table is read, and gives up on one at the first part
 * that does not come.
 */

#include "volumes.h"
#include "partitions.h"

#include <mach.h>
#include <mach/cap_name_hash.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach_init.h>			/* name_server_port */
#include <servers/netname.h>
#include <servers/netname_defs.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TABLE_MS	30000		/* what a disk is given for a part of it: one
					 * that rests has to start turning first */

static struct driver	*the_driver;
static struct volume	*volumes;	/* in the order that they were found */

/* ---- names ---- */

static void	name_put(struct volume *v, int by, const char *fmt, ...)
			__attribute__((format(printf, 3, 4)));

/* One that is longer than the name server keeps is none: cut, it could be another's. */
static void
name_put(struct volume *v, int by, const char *fmt, ...)
{
	struct volume_name	*n = &v->name[by];
	va_list			ap;
	int			long_as;

	va_start(ap, fmt);
	long_as = vsnprintf(n->is, sizeof n->is, fmt, ap);
	va_end(ap);
	if (long_as < 0 || (size_t)long_as >= sizeof n->is)
		n->is[0] = '\0';
	else
		n->id = cap_name_hash(n->is);
}

/* A disk may say anything for its serial number.  With a '/' it could be a partition of
 * another's. */
static int
serial_is_a_name(const char *s)
{
	if (*s == '\0')
		return 0;
	for (; *s != '\0'; s++)
		if (*s < ' ' || *s > '~' || *s == '/')
			return 0;
	return 1;
}

static void
names_make(struct volume *v, const struct partition *p)
{
	const struct driver_disk	*k = v->disk;
	char				entry[12] = "";

	if (v->number != 0)
		(void)snprintf(entry, sizeof entry, "/%u", v->number);
	name_put(v, BY_PLACE, "%s/%u%s", the_driver->name, k->number, entry);
	if (serial_is_a_name(k->serial))
		name_put(v, BY_SERIAL, "serial:%s%s", k->serial, entry);
	if (p != NULL && p->id[0] != '\0')
		name_put(v, BY_ID, "partuuid:%s", p->id);
	if (p != NULL && p->name[0] != '\0')
		name_put(v, BY_NAME, "part:%s", p->name);
}

/* Whether another of this task's has it too. */
static int
is_shared(const struct volume_name *n)
{
	const struct volume	*v;
	int			i;

	for (v = volumes; v != NULL; v = v->next)
		for (i = 0; i < VOLUME_NAMES; i++)
			if (&v->name[i] != n && v->name[i].is[0] != '\0' &&
			    v->name[i].id == n->id)
				return 1;
	return 0;
}

/* Why it is not found by one of its names, once. */
static void
say_not_found(const struct volume *v, struct volume_name *n, const char *why)
{
	if (!n->said)
		driver_log(the_driver, "disk %u/%u is not to be found as \"%s\": %s",
			   v->disk->number, v->number, n->is, why);
	n->said = 1;
}

/* Every volume is found by the names that are its own, and by no others: asked whenever
 * there is one more, or one less.  How many of them are another task's; and `final', that
 * they are said to be. */
static int
names_ask(int final)
{
	mach_port_t	sig = MACH_PORT_NULL;
	struct volume	*v;
	kern_return_t	kr;
	int		i, others = 0;

	kr = urmach_netname_signature(&sig);
	if (kr != KERN_SUCCESS) {
		driver_log(the_driver, "WRONG -- its disks are found by nobody: it has "
			   "nothing to sign their names with (0x%x)", kr);
		return 0;
	}
	for (v = volumes; v != NULL; v = v->next)
		for (i = 0; i < VOLUME_NAMES; i++) {
			struct volume_name	*n = &v->name[i];

			if (n->is[0] == '\0')
				continue;
			if (is_shared(n)) {
				if (n->out)
					(void)netname_check_out(name_server_port, n->is,
								sig);
				n->out = 0;
				say_not_found(v, n, "it is another's name too");
				continue;
			}
			if (n->out)
				continue;
			kr = netname_check_in(name_server_port, n->is, sig, v->port);
			n->out = kr == NETNAME_SUCCESS;
			others += kr == NETNAME_NOT_YOURS;
			if (n->out)
				n->said = 0;
			else if (final || kr != NETNAME_NOT_YOURS)
				say_not_found(v, n, kr == NETNAME_NOT_YOURS
					      ? "another task has something by that name"
					      : "the name server does not take it");
		}
	return others;
}

/*
 * 🔴 AND A NAME MAY BE THAT TASK'S OF WHICH THIS ONE HAS THE DEVICE, for as long as the
 * kernel is at the end of it: the ports of a task go one by one, and the death of the task
 * is known before they have (#968).  So a name that is another's is asked for a few times
 * more, the first time that any are.
 */
static void
names_settle(void)
{
	static int	asked;
	int		tries = asked ? 0 : 10;

	asked = 1;
	while (names_ask(tries == 0) != 0 && tries-- > 0)
		(void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 10);
}

/* ---- volumes ---- */

struct volume *
volume_of(mach_port_t port)
{
	struct volume	*v;

	for (v = volumes; v != NULL && v->port != port; v = v->next)
		;
	return v;
}

static struct volume *
volume_make(struct driver_disk *k, const struct partition *p)
{
	struct volume	*v = malloc(sizeof *v), **last;
	kern_return_t	kr = KERN_RESOURCE_SHORTAGE;

	if (v != NULL) {
		memset(v, 0, sizeof *v);
		v->disk = k;
		v->blocks = k->blocks;
		if (p != NULL) {
			v->number = p->number;
			v->first = p->first;
			v->blocks = p->last - p->first + 1;
			v->ours = p->ours;
		}
		kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
					&v->port);
		if (kr == KERN_SUCCESS) {
			kr = mach_port_insert_right(mach_task_self(), v->port, v->port,
						    MACH_MSG_TYPE_MAKE_SEND);
			if (kr == KERN_SUCCESS)
				kr = mach_port_move_member(mach_task_self(), v->port,
							   the_driver->serve_set);
			if (kr != KERN_SUCCESS)
				(void)mach_port_destroy(mach_task_self(), v->port);
		}
	}
	if (kr != KERN_SUCCESS) {
		driver_log(the_driver, "disk %u/%u is served to nobody: no port for it "
			   "(0x%x)", k->number, p != NULL ? p->number : 0, kr);
		free(v);
		return NULL;
	}
	names_make(v, p);
	if (p != NULL && p->name[0] != '\0' && v->name[BY_NAME].is[0] == '\0')
		driver_log(the_driver, "disk %u/%u has a name that is too long to be found "
			   "by", k->number, v->number);
	for (last = &volumes; *last != NULL; last = &(*last)->next)
		;
	*last = v;
	return v;
}

/* It is no more: nobody finds it, and nobody has a window on it. */
static void
volume_end(struct volume *v)
{
	struct volume	**p;
	mach_port_t	sig;
	int		i;

	windows_end_on(v);
	for (p = &volumes; *p != v; p = &(*p)->next)
		;
	*p = v->next;
	if (urmach_netname_signature(&sig) == KERN_SUCCESS)
		for (i = 0; i < VOLUME_NAMES; i++)
			if (v->name[i].out)
				(void)netname_check_out(name_server_port,
							v->name[i].is, sig);
	(void)mach_port_destroy(mach_task_self(), v->port);
	free(v);
}

/* ---- the table ---- */

struct reader {
	struct driver_disk	*k;
	struct driver_dma	dma;
	int			mute;	/* it did not answer once: it is not asked again */
	int			lost;	/* and may write in our memory still */
};

static int
table_read(void *arg, uint64_t block, void *to, uint32_t bytes)
{
	struct reader			*r = arg;
	struct driver_disk		*k = r->k;
	struct driver_disk_command	c;
	kern_return_t			kr = KERN_FAILURE;
	int				slot;

	if (r->mute)
		return 1;
	memset(&c, 0, offsetof(struct driver_disk_command, segment));
	c.what = DRIVER_DISK_READ;
	c.block = block;
	c.blocks = bytes / k->block_bytes;
	c.bytes = bytes;
	c.segments = 1;
	c.segment[0] = (struct driver_segment){ r->dma.device_addr, bytes, 0 };
	slot = driver_command_begin(k->commands);
	if (slot >= 0) {
		if (k->ops->write(k->arg, (unsigned int)slot, &c)) {
			driver_command_give(k->commands, (unsigned int)slot);
			kr = driver_command_wait(k->commands, (unsigned int)slot,
						 TABLE_MS);
			if (kr == KERN_SUCCESS && k->ops->whole != NULL &&
			    !k->ops->whole(k->arg, (unsigned int)slot, &c))
				kr = KERN_FAILURE;
		}
		driver_command_end(k->commands, (unsigned int)slot);
	}
	r->lost = kr == KERN_OPERATION_TIMED_OUT;
	r->mute = r->lost || slot < 0;
	if (kr == KERN_SUCCESS)
		memcpy(to, (const void *)r->dma.va, bytes);
	return kr != KERN_SUCCESS;
}

/* What the disk's table says now, or NULL where nothing can be read of it. */
static struct partitions *
table_of(struct driver_disk *k)
{
	struct reader		r = { k, { 0 }, 0, 0 };
	struct partitions_disk	d = { k->blocks, k->block_bytes, table_read, &r };
	struct partitions	*t = malloc(sizeof *t);

	if (t == NULL || driver_dma_alloc(the_driver, PARTITIONS_READ_MAX, &r.dma)
			 != KERN_SUCCESS) {
		driver_log(the_driver, "disk %u: there is no memory to read its table",
			   k->number);
		free(t);
		return NULL;
	}
	partitions_read(&d, t);
	if (r.lost)
		driver_dma_leave(the_driver, &r.dma);
	else
		driver_dma_free(the_driver, &r.dma);
	return t;
}

/* What say_table() would say, as a number. */
static uint64_t
to_say(const struct partitions *t)
{
	uint64_t	is = t->table + 1;
	unsigned int	i;

	for (i = 0; i < 2; i++)
		is = is * 31 + (uintptr_t)t->wrong[i];
	for (i = 0; i < t->n; i++)
		if (t->p[i].refused != NULL)
			is = is * 31 + (uintptr_t)t->p[i].refused + t->p[i].number;
	return is;
}

/* Once: a table is read again whenever it may have been written. */
static void
say_table(struct driver_disk *k, const struct partitions *t)
{
	unsigned int	i;

	if (k->said == to_say(t))
		return;
	k->said = to_say(t);
	switch (t->table) {
	case PARTITIONS_NONE:
		driver_log(the_driver, "disk %u has no table of partitions", k->number);
		return;
	case PARTITIONS_UNREAD:
		driver_log(the_driver, "disk %u: its first block cannot be read, and it "
			   "is served whole or not at all", k->number);
		return;
	case PARTITIONS_WRONG:
		driver_log(the_driver, "disk %u has a GPT that does not hold, and none of "
			   "its partitions is served: of the first copy, %s; of the "
			   "second, %s", k->number, t->wrong[0], t->wrong[1]);
		return;
	case PARTITIONS_GPT:
		if (t->wrong[0] != NULL)
			driver_log(the_driver, "disk %u is read by the second copy of its "
				   "GPT, which is not repaired here: of the first, %s",
				   k->number, t->wrong[0]);
		break;
	case PARTITIONS_MBR:
		break;
	}
	for (i = 0; i < t->n; i++)
		if (t->p[i].refused != NULL)
			driver_log(the_driver, "disk %u/%u is not served: %s", k->number,
				   t->p[i].number, t->p[i].refused);
}

static void
say_volume(const struct volume *v)
{
	char	names[VOLUME_NAMES * (VOLUME_NAME_MAX + 4)] = "";
	size_t	n = 0;
	int	i;

	/* A partition's place is what the line begins with. */
	for (i = v->number == 0 ? BY_PLACE : BY_PLACE + 1; i < VOLUME_NAMES; i++)
		if (v->name[i].out)
			n += (size_t)snprintf(names + n, sizeof names - n, "%s\"%s\"",
					      n != 0 ? ", " : "", v->name[i].is);
	if (v->number == 0)
		driver_log(the_driver, "disk %u, %llu blocks of %u bytes, is served as %s "
			   "(#965)", v->disk->number, (unsigned long long)v->blocks,
			   v->disk->block_bytes, names);
	else
		driver_log(the_driver, "disk %u/%u, %llu blocks from %llu on, %s: %s "
			   "(#967)", v->disk->number, v->number,
			   (unsigned long long)v->blocks, (unsigned long long)v->first,
			   v->ours ? "Uros's" : "another system's", names);
}

/* Whether `v' is that partition as it was: where, whose, and by the same names. */
static int
is_still(const struct volume *v, const struct partition *p)
{
	struct volume	now;
	int		i;

	if (p->refused != NULL || v->number != p->number || v->first != p->first ||
	    v->blocks != p->last - p->first + 1 || v->ours != p->ours)
		return 0;
	memset(&now, 0, sizeof now);
	now.disk = v->disk;
	now.number = v->number;
	names_make(&now, p);
	for (i = 0; i < VOLUME_NAMES; i++)
		if (strcmp(now.name[i].is, v->name[i].is) != 0)
			return 0;
	return 1;
}

void
volumes_again(struct driver_disk *k)
{
	struct partitions	*t = table_of(k);
	struct volume		*v, *next;
	unsigned int		i, n = t != NULL ? t->n : 0;
	unsigned char		done[PARTITIONS_MAX];	/* it was there, or cannot be */

	memset(done, 0, sizeof done);
	for (v = volumes; v != NULL; v = next) {
		next = v->next;
		if (v->disk != k || v->number == 0)
			continue;
		for (i = 0; i < n && !is_still(v, &t->p[i]); i++)
			;
		if (i < n) {
			done[i] = 1;
			continue;
		}
		driver_log(the_driver, "disk %u/%u is no more what it was, and nobody has "
			   "it any longer", k->number, v->number);
		volume_end(v);
	}
	if (t != NULL)
		say_table(k, t);
	for (i = 0; i < n; i++)
		if (!done[i])
			done[i] = t->p[i].refused != NULL ||
				  volume_make(k, &t->p[i]) == NULL;
	names_settle();
	for (v = volumes; v != NULL; v = v->next)
		for (i = 0; i < n; i++)
			if (v->disk == k && v->number == t->p[i].number && !done[i])
				say_volume(v);
	free(t);
}

void
volumes_make(struct driver *d, struct driver_disk *disks)
{
	struct driver_disk	*k;

	the_driver = d;
	for (k = disks; k != NULL; k = k->next)
		k->whole = volume_make(k, NULL);
	names_settle();
	for (k = disks; k != NULL; k = k->next)
		if (k->whole != NULL) {
			say_volume(k->whole);
			volumes_again(k);
		}
}
