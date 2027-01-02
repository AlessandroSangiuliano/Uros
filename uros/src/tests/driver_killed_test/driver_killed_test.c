/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * driver_killed_test -- the driver of a disk killed while the disk is in use (#968): the HAL
 * starts another in its place, whoever uses the disk carries on, and no other device notices.
 *
 * Three are at work, each an operation after the other:
 *
 *   - the file: a page is added to a file of /mnt/disk2 and brought to the disk, by
 *     ext_server, whose device libblk has open;
 *   - the partition: `scratch', on the same controller, opened here by libblk, is written, from
 *     memory that was lent to the disk and from memory that was not, and read back at once;
 *   - the other disk: the boot's, which another driver has, is read.
 *
 * And the driver of the first two is killed, KILLS times, by its task, as an administrator may
 * who has the master host port:
 *
 *   [1] the HAL starts it again each time, and has started no other driver meanwhile;
 *   [2] whoever writes the file is refused nothing, and goes on after each;
 *   [3] whoever writes the partition the same, and reads what it wrote;
 *   [4] whoever reads the other disk is refused nothing;
 *   [5] a driver that is stopped on request is one that none comes in the place of: what is
 *       asked of its disk is refused, and soon; and once it is started again it is answered;
 *   [6] and the root, which is on that controller too, is read as before.
 *
 * What the file holds, a page for each that was answered, the harness looks for on the disk
 * itself afterwards.  How long each waited is said: from a kill to its next answer.
 */

#include <mach.h>
#include <mach/bootstrap.h>		/* bootstrap_ports() */
#include <mach/cap_name_hash.h>
#include <mach/cap_types.h>
#include <mach_init.h>			/* name_server_port */
#include <sa_mach.h>			/* printf_init() */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <blk.h>
#include <libcap.h>
#include <libvfs.h>
#include <servers/netname.h>
#include <servers/netname_wait.h>

#include "blkq.h"			/* blkq_about(), to know whose disk it is */
#include "device_master.h"
#include "disk_use.h"
#include "hal.h"			/* hal.defs's */
#include "hal_device.h"			/* struct hal_device_info, HAL_DRIVER_* */
#include "kill_by_name.h"

#define PAGE		4096u
#define KILLS		3
#define THERE_MS	30000		/* for what is to be there, or to go on */
#define GOES_ON		20		/* operations after a kill, for who went on */
#define FILE_NAME	"/mnt/disk2/killed.dat"
#define FILE_PAGES	2048u		/* and no more: the partition has 15 MiB */
#define FILE_WORD(page, word)	(((uint64_t)(page) << 32 | (word)) * 0x9E3779B97F4A7C15ull)

static int		asked, passed;

static void
arm(int ok)
{
	asked++;
	passed += ok != 0;
}

/* ---- who is at work ---- */

struct worker {
	const char		*what;
	kern_return_t		(*one)(struct worker *w, unsigned int n);
	int			pace_ms;	/* between one and the next */
	volatile int		stop, paused, resting;
	volatile unsigned int	done;		/* operations answered as they should be */
	volatile unsigned int	refused;
	volatile kern_return_t	why;		/* the first */
	volatile int64_t	since;		/* of the last answer */
	volatile int64_t	longest;	/* between two, since it was made zero */
	struct blk_dev		*dev;
	uint8_t			*page[2];
	vfs_fd_t		fd;
};

static void *
work(void *arg)
{
	struct worker	*w = arg;
	unsigned int	n = 0;
	kern_return_t	kr;
	int64_t		now;

	w->since = now_us();
	while (!w->stop) {
		if (w->paused) {
			w->resting = 1;
			rest(5);
			w->since = now_us();
			continue;
		}
		w->resting = 0;
		kr = w->one(w, n++);
		now = now_us();
		if (kr == KERN_SUCCESS)
			w->done++;
		else {
			if (w->refused++ == 0)
				w->why = kr;
			rest(5);
		}
		if (now - w->since > w->longest)
			w->longest = now - w->since;
		w->since = now;
		if (w->pace_ms != 0)
			rest(w->pace_ms);
	}
	return NULL;
}

/* A page more of the file, and on its disk. */
static kern_return_t
file_grows(struct worker *w, unsigned int n)
{
	uint64_t	*p = (uint64_t *)w->page[0];
	unsigned int	i;

	(void)n;
	if (w->done >= FILE_PAGES)
		return KERN_SUCCESS;
	for (i = 0; i < PAGE / 8; i++)
		p[i] = FILE_WORD(w->done, i);
	if (vfs_write(w->fd, p, PAGE) != (ssize_t)PAGE)
		return KERN_FAILURE;
	return vfs_sync(w->fd) == 0 ? KERN_SUCCESS : KERN_ABORTED;
}

/* A page of the partition written, out of the one memory or the other, and read into the
 * other one. */
static kern_return_t
partition_holds(struct worker *w, unsigned int n)
{
	uint64_t		*from = (uint64_t *)w->page[n & 1],
				*to = (uint64_t *)w->page[~n & 1];
	const recnum_t		at = n % (blk_capacity_sectors(w->dev) / 8) * 8;
	struct blk_piece	p = { .recnum = at, .at = (vm_address_t)from, .bytes = PAGE };
	unsigned int		i;

	for (i = 0; i < PAGE / 8; i++)
		from[i] = (uint64_t)n << 32 | i;
	if (blk_move(w->dev, 1, &p, 1) != 0)
		return p.kr;
	memset(to, 0, PAGE);
	p.at = (vm_address_t)to;
	if (blk_move(w->dev, 0, &p, 1) != 0)
		return p.kr;
	for (i = 0; i < PAGE / 8; i++)
		if (to[i] != ((uint64_t)n << 32 | i))
			return KERN_MEMORY_ERROR;
	return KERN_SUCCESS;
}

static kern_return_t
other_is_read(struct worker *w, unsigned int n)
{
	const recnum_t		pages = blk_capacity_sectors(w->dev) / 8;
	struct blk_piece	p = { .recnum = n * 2654435761u % pages * 8,
				      .at = (vm_address_t)w->page[0], .bytes = PAGE };

	return blk_move(w->dev, 0, &p, 1) != 0 ? p.kr : KERN_SUCCESS;
}

/* `more' operations from now on, waited for; how many came. */
static int
goes_on(const struct worker *w, unsigned int from, unsigned int more)
{
	const int64_t	t0 = now_us();

	while (w->done - from < more && now_us() - t0 < THERE_MS * 1000LL)
		rest(5);
	return w->done - from >= more;
}

/* ---- the drivers ---- */

static mach_port_t		hal;
static struct hal_device_info	*device;
static unsigned int		devices;

static int
starts_of(unsigned int bdf, int *state)
{
	int	starts = -1;

	*state = HAL_DRIVER_NONE;
	(void) hal_get_driver_state(hal, bdf >> 8, bdf >> 3 & 31, bdf & 7, state, &starts);
	return starts;
}

static unsigned int
bdf_of(const struct hal_device_info *d)
{
	return d->bus << 8 | d->slot << 3 | d->func;
}

/* The starts of every driver but one, in one number. */
static int
others_started(unsigned int but)
{
	unsigned int	i;
	int		state, sum = 0;

	for (i = 0; i < devices; i++)
		if (bdf_of(&device[i]) != but)
			sum += starts_of(bdf_of(&device[i]), &state);
	return sum;
}

static const char *
driver_name(unsigned int bdf, urmach_task_name_data_t name)
{
	mach_msg_type_number_t	len = URMACH_TASK_NAME_MAX;

	name[0] = '\0';
	(void) hal_get_device_driver(hal, bdf >> 8, bdf >> 3 & 31, bdf & 7, name, &len);
	return name;
}

/* ---- the arms ---- */

static struct worker	file = { .what = "the file", .one = file_grows, .pace_ms = 4 },
			partition = { .what = "the partition", .one = partition_holds },
			other = { .what = "the other disk", .one = other_is_read };

static void
killed(unsigned int bdf)
{
	urmach_task_name_data_t	name;
	const char		*why = NULL;
	const int		others = others_started(bdf);
	int			i, state, before, starts, again = 0, went[3] = { 0, 0, 0 };
	struct worker		*w[3] = { &file, &partition, &other };
	unsigned int		from[3], j, met = 0;
	int64_t			t0, up;

	for (i = 0; i < KILLS && why == NULL; i++) {
		before = starts_of(bdf, &state);
		(void) driver_name(bdf, name);
		for (j = 0; j < 3; j++) {
			from[j] = w[j]->done;
			w[j]->longest = 0;
		}
		t0 = now_us();
		why = kill_by_name(name);
		if (why != NULL)
			break;
		do {
			rest(2);
			starts = starts_of(bdf, &state);
			up = now_us() - t0;
		} while (starts != before + 1 && up < THERE_MS * 1000LL);
		again += starts == before + 1 && state == HAL_DRIVER_RUNNING;
		for (j = 0; j < 3; j++)
			went[j] += goes_on(w[j], from[j], GOES_ON);
		met++;
		printf("driver_killed_test: %s killed: start %d after %lld ms; the longest "
		       "wait of who writes the file %lld ms, of who writes the partition "
		       "%lld, of who reads the other disk %lld.%03lld\n", name, starts,
		       (long long)up / 1000, (long long)file.longest / 1000,
		       (long long)partition.longest / 1000, (long long)other.longest / 1000,
		       (long long)other.longest % 1000);
	}
	if (why != NULL)
		printf("driver_killed_test: \"%s\" was not killed: %s\n", name, why);
	state = others_started(bdf);
	arm(why == NULL && again == KILLS && state == others);
	printf("driver_killed_test: [1] killed %u times, the driver was started again %d times, "
	       "and any other %d times%s\n", met, again, state - others,
	       why == NULL && again == KILLS && state == others ? "" : " -- WRONG");
	for (j = 0; j < 3; j++) {
		const int	ok = went[j] == KILLS && w[j]->refused == 0;

		arm(ok);
		printf("driver_killed_test: [%u] %s: %u operations answered, %u refused (the "
		       "first 0x%x), and %d times of %d it went on%s\n", j + 2, w[j]->what,
		       w[j]->done, w[j]->refused, w[j]->why, went[j], KILLS,
		       ok ? "" : " -- WRONG");
	}
}

/* With the file at rest: what it has not brought to the disk would be refused for good. */
static void
stopped(unsigned int bdf, uint32_t class_code)
{
	struct uros_cap	cap;
	kern_return_t	kr, stop = KERN_FAILURE, start = KERN_FAILURE;
	unsigned int	from, refused;
	int64_t		t0, soon;
	int		ok, answered, state;

	file.paused = 1;
	for (t0 = now_us(); !file.resting && now_us() - t0 < THERE_MS * 1000LL; )
		rest(5);
	from = partition.refused;
	kr = cap_request(RESOURCE_DRIVER_ADMIN, class_code,
			 CAP_OP_DRIVER_STOP | CAP_OP_DRIVER_START, 0, &cap);
	t0 = now_us();
	if (kr == KERN_SUCCESS)
		stop = hal_stop_driver(hal, bdf >> 8, bdf >> 3 & 31, bdf & 7, (char *)&cap,
				       sizeof cap);
	while (partition.refused == from && now_us() - t0 < THERE_MS * 1000LL)
		rest(2);
	soon = now_us() - t0;
	refused = partition.refused - from;
	(void) starts_of(bdf, &state);
	if (kr == KERN_SUCCESS)
		start = hal_start_driver(hal, bdf >> 8, bdf >> 3 & 31, bdf & 7, (char *)&cap,
					 sizeof cap);
	answered = goes_on(&partition, partition.done, GOES_ON);
	ok = stop == KERN_SUCCESS && refused != 0 && state == HAL_DRIVER_STOPPED &&
	     start == KERN_SUCCESS && answered && other.refused == 0;
	arm(ok);
	printf("driver_killed_test: [5] stopped on request, 0x%x, the driver is not waited "
	       "for: refused after %lld ms, 0x%x; and started again, 0x%x, it is %s%s\n", stop,
	       (long long)soon / 1000, partition.why, start, answered ? "used as before" :
	       "used by nobody", ok ? "" : " -- WRONG");
}

static void
root_is_read(void)
{
	vm_address_t	data = 0;
	vm_size_t	bytes = 0;
	kern_return_t	kr = vfs_read_whole("/hello_exec", 16 << 20, &data, &bytes);
	const int	ok = kr == KERN_SUCCESS && bytes > 4 &&
			     memcmp((const void *)data, "\177ELF", 4) == 0;

	arm(ok);
	printf("driver_killed_test: [6] a program read from the root: 0x%x, %lu bytes%s\n", kr,
	       (unsigned long)bytes, ok ? "" : " -- WRONG");
	if (data != 0)
		(void) vm_deallocate(mach_task_self(), data, bytes);
}

/* ---- */

/* The partition's, with a page that is lent to its disk, and one that is not. */
static int
opened(struct worker *w, const char *name, int lent)
{
	static uint8_t		plain[2][2 * PAGE];
	static int		n;
	struct buffer		b;

	w->page[0] = w->page[1] = (uint8_t *)(((vm_address_t)plain[n++] + PAGE - 1) &
					      ~(vm_address_t)(PAGE - 1));
	w->dev = blk_open_cap(name_server_port, master, name, 1);
	if (w->dev == NULL)
		return 0;
	if (!lent)
		return 1;
	if (buffer_get(&b, 1) != KERN_SUCCESS ||
	    blk_lend(w->dev, (vm_address_t)b.va, PAGE, b.region, &b.at) != KERN_SUCCESS)
		return 0;
	w->page[1] = b.va;
	return 1;
}

static int
ready(unsigned int *bdf, uint32_t *class_code)
{
	urmach_task_name_data_t	name;
	char			of[80] = "";
	static uint8_t		page[2 * PAGE];
	vm_offset_t		buf = 0;
	mach_msg_type_number_t	bytes = 0;
	struct blkq_about	is;
	mach_port_t		port = MACH_PORT_NULL;
	unsigned int		i;

	if (netname_wait_for(name_server_port, "hal", THERE_MS, &hal) != KERN_SUCCESS ||
	    hal_list_devices(hal, &buf, &bytes, &devices) != KERN_SUCCESS ||
	    netname_wait_for(name_server_port, "part:scratch", THERE_MS, &port)
	    != KERN_SUCCESS || blkq_about(port, &is) != KERN_SUCCESS)
		return 0;
	(void) mach_port_deallocate(mach_task_self(), port);
	*bdf = is.device;
	device = (struct hal_device_info *)buf;
	for (i = 0; i < devices; i++) {
		if (bdf_of(&device[i]) == *bdf)
			*class_code = device[i].class_rev >> 8;
		else if (device[i].class_rev >> 24 == 0x01 &&
			 strncmp(driver_name(bdf_of(&device[i]), name), "virtio_disk@", 12) == 0)
			(void) snprintf(of, sizeof of, "%s/0/1", name);
	}
	if (of[0] == '\0' || !opened(&partition, "part:scratch", 1) || !opened(&other, of, 0))
		return 0;
	if (vfs_wait_root(THERE_MS) != 0)
		return 0;
	file.page[0] = (uint8_t *)(((vm_address_t)page + PAGE - 1) & ~(vm_address_t)(PAGE - 1));
	file.fd = vfs_open(FILE_NAME, VFS_O_RDWR | VFS_O_CREAT | VFS_O_TRUNC, 0644);
	return file.fd != VFS_FD_INVALID;
}

int
main(void)
{
	mach_port_t	host = MACH_PORT_NULL, wired, paged, security;
	struct worker	*w[3] = { &file, &partition, &other };
	pthread_t	t[3];
	unsigned int	bdf = 0, i;
	uint32_t	class_code = 0;
	int		ok = 1;

	if (bootstrap_ports(bootstrap_port, &host, &master, &wired, &paged, &security)
	    != KERN_SUCCESS)
		return 1;
	printf_init(master);
	printf("driver_killed_test: started\n");
	if (!ready(&bdf, &class_code)) {
		printf("driver_killed_test: a disk, or the file, was not to be had -- WRONG\n");
		printf("driver_killed_test: 0 of 6 arms passed -- WRONG\n");
		return 0;
	}
	for (i = 0; i < 3; i++)
		if (pthread_create(&t[i], NULL, work, w[i]) != 0)
			return 1;
	for (i = 0; i < 3; i++)
		ok &= goes_on(w[i], 0, GOES_ON);
	if (!ok)
		printf("driver_killed_test: one of the three does nothing with every driver "
		       "alive -- WRONG\n");
	killed(bdf);
	stopped(bdf, class_code);
	root_is_read();
	for (i = 0; i < 3; i++) {
		w[i]->stop = 1;
		(void) pthread_join(t[i], NULL);
	}
	(void) vfs_close(file.fd);
	blk_close(partition.dev);
	blk_close(other.dev);
	/* The harness's, for what is on the disk. */
	printf("driver_killed_test: %s has %u pages\n", FILE_NAME,
	       file.done < FILE_PAGES ? file.done : FILE_PAGES);
	printf("driver_killed_test: %d of %d arms passed%s\n", passed, asked,
	       ok && passed == asked && asked == 6 ? "" : " -- WRONG");
	return 0;
}
