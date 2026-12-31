/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 * SPDX-License-Identifier: MIT
 */

/*
 * cap_test_disks.c -- cap_test's arms on block_device_server: its handles, which are opened
 * with a capability, and the memory that it moves to and from.
 *
 * i386's alone (#968).  x86-64's disks are served by chora's drivers, by windows and queues:
 * blkq_test and volume_test ask of those what these arms ask of the handles.
 */

#include <stdio.h>
#include <string.h>
#include <mach.h>
#include <mach_init.h>
#include <mach/clock.h>
#include <mach/clock_types.h>
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>
#include <mach/cap_types.h>
#include <mach/mach_interface.h>
#include <mach/notify.h>
#include <mach/ndr.h>
#include <device/device.h>
#include <device/device_types.h>
#include <libcap.h>
#include <servers/netname.h>

#include "device_master.h"
#include "ahci_batch.h"
#include "cap_test.h"

/*
 * Test [54]: a handle opened on a capability with a deadline stops at it
 * (#747).
 *
 * The block server asks an open handle's capability again when the revocation
 * epoch moves, and a deadline moved nothing: a handle opened on a capability
 * asked for with a lifetime went on reading past it.  cap_server revokes a
 * capability when its deadline comes now, which moves the epoch and sends the
 * block server its notice.  So a read before the deadline must succeed -- the
 * control -- and the handle must be refused with KERN_NO_ACCESS once the
 * deadline has passed: it is read every CT54_POLL_MS from then, for
 * CT54_WAIT_MS at most, and how long the refusal took is said.  As in [50]
 * the clock is read here, so that a control that could not be asked in time
 * is asked again, CT54_TRIES times in all, and then says NOT ASKED and not
 * WRONG.
 */
#define CT54_MS		300u
#define CT54_TRIES	3u	/* #1021: a control too late, asked again */
#define CT54_POLL_MS	20u
#define CT54_WAIT_MS	5000u

static int
a_handle_ends_with_its_deadline(mach_port_t part_port, const char *name)
{
    struct uros_cap        tok;
    security_token_t       null_sec = { { 0, 0 } };
    char                   blob[CAP_TOKEN_MAX];
    mach_port_t            host = mach_host_self(), clk = MACH_PORT_NULL;
    mach_port_t            h = MACH_PORT_NULL;
    io_buf_ptr_t           buf = NULL;
    mach_msg_type_number_t got = 0;
    kern_return_t          kr, okr, r1 = KERN_FAILURE, r2 = KERN_FAILURE;
    uint64_t               before, after, now;
    unsigned int           waits = 0, try;
    int                    asked = 0, late;

    kr = host_get_clock_service(host, URMACH_CAP_CLOCK, &clk);
    (void)mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [54] WRONG — the capability clock could not be "
               "asked for: %d (#747)\n", (int)kr);
        return 0;
    }
    /*
     * #1021: the control -- the request, the open and a first read -- asked
     * again, with a capability of its own, while it comes too late: refused
     * once the deadline had come by the time its answer did, the open with
     * KERN_NO_ACCESS or the first read, it may have been asked after it,
     * and says nothing of the handle.  NOT ASKED after CT54_TRIES of those,
     * with the milliseconds the last stood on; refused with the clock still
     * before the deadline, it was asked in time, and is WRONG below.  The
     * open was not looked at here: on 27/11, at one processor under TCG,
     * it came after the 300 ms in two boots of the merge test on omen, the
     * block server saying CAP_ERR_EXPIRED, and this said WRONG of it.
     */
    for (try = 1; ; try++) {
        memset(&tok, 0, sizeof(tok));
        h = MACH_PORT_NULL;
        r1 = KERN_FAILURE;
        before = ct50_now(clk);
        kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                         CAP_OP_BLK_READ, CT54_MS, &tok);
        okr = KERN_FAILURE;
        if (kr == KERN_SUCCESS) {
            memcpy(blob, &tok, sizeof(tok));
            okr = device_open_cap(part_port, MACH_PORT_NULL, D_READ, null_sec,
                                  (char *)name, blob,
                                  (mach_msg_type_number_t)sizeof(tok), &h);
        }
        if (okr == KERN_SUCCESS) {
            buf = NULL;
            got = 0;
            r1 = device_read(h, 0, 0, 512, &buf, &got);
            if (r1 == KERN_SUCCESS && buf != NULL && got > 0)
                (void)vm_deallocate(mach_task_self(), (vm_offset_t)buf, got);
        }
        after = ct50_now(clk);
        late = before != 0 && after != 0 && kr == KERN_SUCCESS &&
               after >= tok.expires &&
               (okr == KERN_NO_ACCESS ||
                (okr == KERN_SUCCESS && r1 != KERN_SUCCESS));
        if (!late || try == CT54_TRIES)
            break;
        if (okr == KERN_SUCCESS) {
            (void)device_close(h);
            (void)mach_port_deallocate(mach_task_self(), h);
        }
    }
    if (before == 0 || after == 0 || late) {
        if (before == 0 || after == 0)
            printf("cap_test: [54] WRONG — the capability clock could not be "
                   "read (#747)\n");
        else
            printf("cap_test: [54] NOT ASKED — the control came too late in "
                   "%u tries: the last time %s was refused %llu ms after the "
                   "capability was asked for, the capability clock %llu ms "
                   "past its deadline when it answered, its lifetime %u ms "
                   "(#747, #1021)\n", try,
                   okr == KERN_SUCCESS ? "the first read" : "the open",
                   (unsigned long long)((after - before) / 1000000ULL),
                   (unsigned long long)((after - tok.expires) / 1000000ULL),
                   CT54_MS);
        if (okr == KERN_SUCCESS) {
            (void)device_close(h);
            (void)mach_port_deallocate(mach_task_self(), h);
        }
        (void)mach_port_deallocate(mach_task_self(), clk);
        return before != 0 && after != 0;
    }
    now = after;
    if (okr == KERN_SUCCESS) {
        /* From the deadline on, by the clock it is written on, until refused. */
        do {
            (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT,
                                CT54_POLL_MS);
            now = ct50_now(clk);
            if (now != 0 && now >= tok.expires) {
                buf = NULL;
                got = 0;
                r2 = device_read(h, 0, 0, 512, &buf, &got);
                if (r2 == KERN_SUCCESS && buf != NULL && got > 0)
                    (void)vm_deallocate(mach_task_self(), (vm_offset_t)buf,
                                        got);
                asked = 1;
            }
        } while (now != 0 && (!asked || r2 == KERN_SUCCESS) &&
                 now < tok.expires + (uint64_t)CT54_WAIT_MS * 1000000ULL &&
                 ++waits < 2 * (CT54_MS + CT54_WAIT_MS) / CT54_POLL_MS);
        (void)device_close(h);
        (void)mach_port_deallocate(mach_task_self(), h);
    }
    (void)mach_port_deallocate(mach_task_self(), clk);

    if (now == 0) {
        printf("cap_test: [54] WRONG — the capability clock could not be read "
               "while waiting for the deadline (#747)\n");
        return 0;
    }
    if (kr == KERN_SUCCESS && okr == KERN_SUCCESS && r1 == KERN_SUCCESS &&
        asked && r2 == KERN_NO_ACCESS) {
        printf("cap_test: [54] %s: a handle opened on a capability asked for "
               "with %u ms read before its deadline and was refused with "
               "KERN_NO_ACCESS within %llu ms after it (#747)\n", name,
               CT54_MS, (unsigned long long)((now - tok.expires) / 1000000ULL));
        return 1;
    }
    printf("cap_test: [54] WRONG — %s: a capability asked for with %u ms "
           "(%d), the open %d, a read before its deadline %d and the reads "
           "after it, for %llu ms, %d the last, where one must be refused with "
           "KERN_NO_ACCESS(%d) (#747)\n", name, CT54_MS, (int)kr, (int)okr,
           (int)r1, asked ? (unsigned long long)((now - tok.expires) / 1000000ULL)
           : 0ULL, asked ? (int)r2 : -1, (int)KERN_NO_ACCESS);
    return 0;
}

/*
 * Whether the partition behind `part_port` is the boot disk: the one the
 * block server published as "disk0a", which bootstrap stage 2 loads servers
 * from.  1 if it is, 0 if disk0a is another partition, -1 if disk0a is not
 * registered.
 *
 * 🔴 Asked, not read off the candidate list.  Which controller the block
 * server numbers first depends on which controllers are attached and in which
 * PCI slots (#592): virtio-blk under run-x86_64.sh, AHCI under run-qemu.sh,
 * virtio-blk again under run-qemu.sh --virtio-first.  This file
 * used to take the first candidate, 'virtio_blk0a', for the boot disk, so on
 * i386 arm [14] wrote its scratch block into the real boot disk, ahci0a,
 * which the arm exists to leave alone.
 *
 * The block server checks both names in with the same receive right, and a
 * task holds one name for all its send rights to one port, so equal names
 * mean the same partition.
 */
static int
is_the_boot_disk(mach_port_t part_port)
{
    mach_port_t boot = MACH_PORT_NULL;
    int         same;

    if (netname_look_up(name_server_port, "", (char *)"disk0a", &boot)
        != KERN_SUCCESS)
        return -1;
    same = boot == part_port;
    (void)mach_port_deallocate(mach_task_self(), boot);
    return same;
}

/*
 * ── A disk reads into a page belonging to a task with no device ──────
 *
 * 🔴 THIS IS THE `DEVICE_DMA_NO_BDF' HOLE, EXERCISED.  ext_server allocates a
 * page cache and hands the block server the PHYSICAL addresses of it, because
 * it owns no device and has no bus/device/function to name.  Once the disk is
 * confined to what it was granted, those pages are in nobody's domain and the
 * transfer is refused -- correct, diagnosable, and the filesystem stops.
 *
 * So this does exactly what ext_server does, in a test: allocate scatter-
 * gather pages with DEVICE_DMA_NO_BDF, hand their addresses to a disk, and
 * require the bytes to arrive.  What makes it work is the block server
 * translating them through the kernel first -- the server that OWNS the device
 * doing the mapping, which is the shape #432 asked for.
 *
 * 🔑 THE ORACLE IS NOT OURS.  0xEF53 at offset 1080 is the ext2 superblock
 * magic, put there by mke2fs on the host when the image was built.  A test
 * that checked a pattern it wrote itself would pass on a read that returned
 * the buffer unchanged.
 */
/*
 * #747: a buffer's capability goes to the block server as a child derived for
 * it, named by the handle it reads through.  A capability is good for the task
 * it was issued to, and the block server is the one that presents it to the
 * kernel, for every page.  The parent stays this task's: revoking it revokes
 * the child, and the mappings the child bought with it.
 */
static kern_return_t
ct_lend(mach_port_t handle, const struct uros_cap *mine, struct uros_cap *lent)
{
    memset(lent, 0, sizeof(*lent));
    return cap_derive_for(mine, mine->allowed_ops, 0, handle, lent);
}

static kern_return_t
ct_register_dma(mach_port_t handle, const struct uros_cap *mine)
{
    struct uros_cap lent;
    kern_return_t   kr = ct_lend(handle, mine, &lent);

    if (kr == KERN_SUCCESS)
        kr = device_register_dma(handle, (char *)&lent, sizeof(lent));
    return kr;
}

static int
a_disk_reads_into_a_foreign_page(mach_port_t device_port, mach_port_t handle,
                                 const char *name)
{
    kern_return_t          kr;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    io_buf_len_t           got = 0;
    uint64_t               region_id = 0;
    unsigned               magic;
    int                    ok = 0;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != 1) {
        /*
         * KERN_NO_SPACE too, the table full: a task may hold a quarter of it
         * (#535), and the slots that somebody gave back are waited for
         * (#1105), so no boot fills it.
         */
        printf("cap_test: [12] WRONG — no scatter-gather page (kr=%d), so "
               "the arm did not run: a disk reads into a foreign page\n",
               (int)kr);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        return 0;
    }

    /*
     * ── The consent, which is the whole of #432's second gap ─────────
     *
     * 🔴 KNOWING THE ADDRESS IS NOT BEING GIVEN THE BUFFER.  The block server
     * is about to program this page's physical address into a disk, and the
     * kernel will only map it for that disk if somebody holding a capability
     * for the buffer asks.  This task owns the region, so cap_server will
     * issue it one -- after asking the KERNEL whether this task really is the
     * owner, which is the half a policy file cannot know.
     *
     * ⚠️ And then it is HANDED OVER.  The block server keeps the capability,
     * not the buffer: a delegation of use, revocable by this task without the
     * server being asked.
     */
    {
        struct uros_cap buf_cap;

        memset(&buf_cap, 0, sizeof(buf_cap));
        kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                         CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                         0, &buf_cap);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [12] WRONG — cap_server would not issue a "
                   "capability for region %llu this task owns (kr=%d)\n",
                   (unsigned long long)region_id, (int)kr);
            goto out;
        }

        kr = ct_register_dma(handle, &buf_cap);
        if (kr != KERN_SUCCESS) {
            printf("cap_test: [12] WRONG — the block server would not take "
                   "the capability (kr=%d)\n", (int)kr);
            goto out;
        }
    }

    /*
     * ⚠️ Wiped first, so "the read did nothing" cannot pass.  A page that
     * arrives holding what the allocator left in it is a page nobody wrote.
     */
    memset((void *)uva, 0, 4096);

    kr = device_read_phys(handle, D_READ, 0, 4096, pa_list, pa_cnt, &got);

    magic = (unsigned)(((unsigned char *)uva)[1080])
          | ((unsigned)(((unsigned char *)uva)[1081]) << 8);

    if (kr == KERN_SUCCESS && magic == 0xEF53u) {
        printf("cap_test: [12] %s DMA'd into a page this task owns and no "
               "device was granted — 0x%x at +1080, the superblock magic "
               "mke2fs wrote: the server that owns the disk mapped it\n",
               name, magic);
        ok = 1;
    } else {
        printf("cap_test: [12] WRONG — read of %s into a foreign page "
               "answered kr=%d, %u bytes, and +1080 holds 0x%x rather than "
               "0xef53\n", name, (int)kr, (unsigned)got, magic);
    }

out:
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    return ok;
}

/*
 * ── [14] The pages and the byte count are two arguments, and nobody made
 *    them agree (#532) ──────────────────────────────────────────────────
 *
 * A zero-copy read carries a list of physical pages and a count of bytes.
 * Those are two independent numbers from two independent arguments, and
 * `n * 4096` has to be at least the second of them.  Nothing checked it: a
 * one-page list with eight thousand bytes asked for was accepted, the drive
 * was told to move sixteen sectors, and the descriptor table described four.
 *
 * 🔑 The arm runs on EVERY partition it is given rather than on the first
 * one that answers.  That is not thoroughness for its own sake: the disk
 * arms have always run on the preferred disk, which is virtio-blk, so the
 * AHCI physical entry points have been in the driver's ops table since they
 * were written with no client ever reaching them.  A refusal that exists in
 * one driver and not the other is exactly the drift this is here to catch.
 *
 * ⚠️ The covered read runs FIRST and must succeed.  Without it, a server
 * that refused every physical read for some unrelated reason would pass the
 * second half, and the arm would be reporting a broken path as a working
 * check.
 */
/*
 * A block inside every candidate partition, for the reads a write-only handle
 * must be refused ([27]): the last 4096 bytes of a 30720-sector partition,
 * the smallest candidate (x86-64's AHCI test disks).  The writes no longer
 * use it: they go to the last 4096 bytes of the partition scratch_target()
 * chose, whatever its size (#596).
 */
#define SCRATCH_BLOCK	30712u

/*
 * ── #596: where the writes may go ──────────────────────────────────────
 *
 * 🔴 NOT "IS THIS THE BOOT DISK?" ALONE.  [14]'s write half and [27]'s
 * offered writes asked only that (#592), and on x86-64 the partition they
 * wrote was ahci0a: ext_server's root, mounted by that name on every full
 * boot.  The property that matters is whether anybody else holds the
 * partition, and the block server, which keeps every handle with its
 * partition and mode, answers it (DEV_GET_HOLDERS).  A partition somebody
 * else holds -- a filesystem's, a pager's -- gets no write; the same disk's
 * partition c gets them instead when it is registered and nobody holds it
 * (x86-64's first AHCI disk has one for this, make-disk-x86_64.sh);
 * otherwise nothing does, and the line says why.
 */

/* The other handles on the partition behind `port', and of those the ones
 * opened for writing: 1 when the block server answered, 0 when it did not. */
static int
ct_holders(mach_port_t port, unsigned *open, unsigned *writing)
{
    int                    st[DEV_GET_HOLDERS_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_HOLDERS_COUNT;

    if (device_get_status(port, DEV_GET_HOLDERS, (dev_status_t)st, &cnt)
            != KERN_SUCCESS || cnt < DEV_GET_HOLDERS_COUNT)
        return 0;
    *open = (unsigned)st[DEV_GET_HOLDERS_OPEN];
    *writing = (unsigned)st[DEV_GET_HOLDERS_WRITING];
    return 1;
}

/* The first sector of the partition's last 4096 bytes, asked through `port'
 * (DEV_GET_SIZE): 1, or 0 when the size is unknown or under one page. */
static int
ct_last_block(mach_port_t port, recnum_t *block)
{
    int                    info[DEV_GET_SIZE_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_SIZE_COUNT;

    if (device_get_status(port, DEV_GET_SIZE, (dev_status_t)info, &cnt)
            != KERN_SUCCESS || cnt < DEV_GET_SIZE_COUNT
        || info[DEV_GET_SIZE_RECORD_SIZE] <= 0
        || info[DEV_GET_SIZE_DEVICE_SIZE] < 4096)
        return 0;
    *block = (recnum_t)((info[DEV_GET_SIZE_DEVICE_SIZE] - 4096)
                        / info[DEV_GET_SIZE_RECORD_SIZE]);
    return 1;
}

/* Why a partition gets no write, in the words the lines below use. */
static void
ct_why(char *why, size_t len, int boot, int asked, unsigned open,
       unsigned writing)
{
    if (boot != 0)
        snprintf(why, len, "the boot disk, or cannot be told apart from it");
    else if (!asked)
        snprintf(why, len, "a partition the block server would not say "
                 "who holds");
    else
        snprintf(why, len, "held by %u other handle%s, %u for writing -- "
                 "a mounted filesystem's or a pager's", open,
                 open == 1 ? "" : "s", writing);
}

/*
 * The partition a candidate's writes go to: the candidate itself when it is
 * not the boot disk and nobody else holds it, else its disk's partition c
 * when that is registered and nobody holds it -- its port in *tport and its
 * name in tname, and 1.  Otherwise 0, with the line that says why nothing on
 * this disk is written.  Asked of the partition, before this task opens a
 * handle on it: every handle counted is somebody else's.
 */
static int
scratch_target(mach_port_t part_port, const char *name, mach_port_t *tport,
               char *tname, size_t tlen)
{
    unsigned    open = 0, writing = 0;
    int         boot = is_the_boot_disk(part_port), asked = 0;
    char        why[128], swhy[128], sib[32];
    mach_port_t sp = MACH_PORT_NULL;
    size_t      n = strlen(name);

    if (boot == 0) {
        asked = ct_holders(part_port, &open, &writing);
        if (asked && open == 0) {
            *tport = part_port;
            snprintf(tname, tlen, "%s", name);
            return 1;
        }
    }
    ct_why(why, sizeof(why), boot, asked, open, writing);

    if (n == 0 || n >= sizeof(sib) || name[n - 1] == 'c') {
        printf("cap_test: [14] %s is %s — no write is offered on this disk "
               "(#596)\n", name, why);
        return 0;
    }
    memcpy(sib, name, n + 1);
    sib[n - 1] = 'c';
    if (netname_look_up(name_server_port, "", sib, &sp) != KERN_SUCCESS) {
        printf("cap_test: [14] %s is %s, and this disk has no %s — no write "
               "is offered on it (#596)\n", name, why, sib);
        return 0;
    }
    open = writing = 0;
    asked = ct_holders(sp, &open, &writing);
    if (asked && open == 0) {
        printf("cap_test: [14] %s is %s — the writes go to %s, which nobody "
               "else holds (#596)\n", name, why, sib);
        *tport = sp;
        snprintf(tname, tlen, "%s", sib);
        return 1;
    }
    ct_why(swhy, sizeof(swhy), 0, asked, open, writing);
    printf("cap_test: [14] %s is %s, and %s is %s — no write is offered on "
           "this disk (#596)\n", name, why, sib, swhy);
    (void)mach_port_deallocate(mach_task_self(), sp);
    return 0;
}

/*
 * ── #599: a buffer capability belongs to the handle it was handed on ──────
 *
 * The block server kept the capabilities its clients handed over per
 * controller and tried them for any client, so once one client handed its
 * buffer over, every task with a handle on that controller could have had
 * the disk read or write it.  Now they live in the handle, a full handle
 * refuses rather than evicts, and only a DMA buffer's capability is taken.
 * The helpers below open a handle, allocate one page, hand its capability to
 * a handle, and read the partition's first 4 KiB into it.
 */
static mach_port_t
b2_open(mach_port_t part_port, const char *name)
{
    struct uros_cap  tok;
    security_token_t null_sec = { { 0, 0 } };
    char             blob[CAP_TOKEN_MAX];
    mach_port_t      handle = MACH_PORT_NULL;

    memset(&tok, 0, sizeof(tok));
    if (cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                    CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok)
        != KERN_SUCCESS)
        return MACH_PORT_NULL;
    memcpy(blob, &tok, sizeof(tok));
    if (device_open_cap(part_port, MACH_PORT_NULL, D_READ | D_WRITE,
                        null_sec, (char *)name, blob,
                        (mach_msg_type_number_t)sizeof(tok), &handle)
        != KERN_SUCCESS)
        return MACH_PORT_NULL;
    return handle;
}

static void
b2_close(mach_port_t handle)
{
    if (handle == MACH_PORT_NULL)
        return;
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
}

/*
 * Test [65]: a handle whose last holder dies is given back (#713).
 *
 * A client that dies holding a handle gives it back through the no-senders
 * notification the block server asks for at the open.  The kernel hands that
 * notification over as it hands over every message to a port with a protected
 * payload: the payload in its local port, MACH_MSGH_BITS_PROTECTED_PAYLOAD in
 * its bits.  The server compared the bits exactly and looked the handle up by
 * port name, so it never recognised one, and every handle a dead client held
 * stayed until the server ended -- 512 of them, and every open was refused.
 *
 * On a partition nobody else holds (scratch_target), this task opens a handle.
 * It first sends the handle a message with a no-senders notification's id
 * through its send right, as any holder could, and the handle must answer
 * after it: the forgery is handled first, on the same port.  Then the handle's
 * one send right is copied into a task made for the purpose, this task's is
 * given back, and that task is ended without a close.  The count of handles
 * on the partition (DEV_GET_HOLDERS) must come back to what it was before the
 * open within a patience of two hundred waits of 10 ms (ct_window_spent,
 * #1009: the line says how long they took), and the block server's log says
 * "released".
 */
static int
a_handle_is_released_when_its_last_holder_dies(mach_port_t tport,
                                                const char *tname)
{
    mach_no_senders_notification_t fake;
    int                    sz[DEV_GET_SIZE_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_SIZE_COUNT;
    mach_port_t            h = MACH_PORT_NULL, task = MACH_PORT_NULL;
    unsigned               before = 0, held = 0, forged = 0, after = 0, w = 0;
    mach_msg_return_t      mr;
    kern_return_t          skr = KERN_FAILURE, tkr, ikr = KERN_FAILURE;
    struct ct_window       win;
    long                   waited = 0;
    int                    ok_forged, ok_dead;

    if (ct_holders(tport, &before, &w))
        h = b2_open(tport, tname);
    if (h == MACH_PORT_NULL || !ct_holders(tport, &held, &w) ||
        held != before + 1) {
        printf("cap_test: [65] WRONG — %s: a handle and the count of its "
               "holders to begin with: %u open, %u with the handle (#713)\n",
               tname, before, held);
        b2_close(h);
        return 0;
    }

    /* The forgery, and a question behind it on the same port. */
    memset(&fake, 0, sizeof(fake));
    fake.not_header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    fake.not_header.msgh_size = (mach_msg_size_t)(sizeof(fake) -
                                                  sizeof(fake.trailer));
    fake.not_header.msgh_remote_port = h;
    fake.not_header.msgh_local_port = MACH_PORT_NULL;
    fake.not_header.msgh_id = MACH_NOTIFY_NO_SENDERS;
    fake.NDR = NDR_record;
    fake.not_count = 1;
    mr = mach_msg(&fake.not_header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                  fake.not_header.msgh_size, 0, MACH_PORT_NULL, 1000,
                  MACH_PORT_NULL);
    if (mr == MACH_MSG_SUCCESS)
        skr = device_get_status(h, DEV_GET_SIZE, (dev_status_t)sz, &cnt);
    if (!ct_holders(tport, &forged, &w))
        forged = 0;
    ok_forged = mr == MACH_MSG_SUCCESS && skr == KERN_SUCCESS &&
                forged == held;
    if (ok_forged)
        printf("cap_test: [65] %s: a message sent to a handle with a "
               "no-senders notification's id ended nothing: the handle "
               "answered after it, %u open (#713)\n", tname, forged);
    else
        printf("cap_test: [65] WRONG — %s: a message sent to a handle with "
               "a no-senders notification's id (0x%x): the handle answered "
               "%d after it, %u open where %u were (#713)\n", tname,
               (unsigned)mr, (int)skr, forged, held);
    if (skr != KERN_SUCCESS) {
        /* The handle is gone: nothing is left to give to a task. */
        (void)mach_port_deallocate(mach_task_self(), h);
        return 0;
    }

    /* Its one send right in a task made for it, ended without a close. */
    tkr = task_create(mach_task_self(), NULL, 0, FALSE, &task);
    if (tkr == KERN_SUCCESS)
        ikr = mach_port_insert_right(task, h, h, MACH_MSG_TYPE_COPY_SEND);
    if (ikr != KERN_SUCCESS) {
        printf("cap_test: [65] WRONG — %s: no task to hold the handle: "
               "task_create %d, mach_port_insert_right %d (#713)\n", tname,
               (int)tkr, (int)ikr);
        if (MACH_PORT_VALID(task)) {
            (void)task_terminate(task);
            (void)mach_port_deallocate(mach_task_self(), task);
        }
        b2_close(h);
        return 0;
    }
    (void)mach_port_deallocate(mach_task_self(), h);	/* the task's is the last */
    (void)task_terminate(task);
    (void)mach_port_deallocate(mach_task_self(), task);

    ct_window_start(&win, 10);
    for (;;) {
        waited = ct_window_ms(&win);
        if (!ct_holders(tport, &after, &w))
            after = held;
        if (after <= before || ct_window_spent(&win, 2000))	/* #1009 */
            break;
        ct_window_wait(&win);
    }
    ok_dead = after <= before;
    if (ok_dead)
        printf("cap_test: [65] %s: a handle's last send right in a task ended "
               "without a close: %u open before, %u with it, %u after %ld ms "
               "-- given back (#713)\n", tname, before, held, after, waited);
    else
        printf("cap_test: [65] WRONG — %s: a handle's last send right in a "
               "task ended without a close: %u open before, %u with it, still "
               "%u after %ld ms (#713)\n", tname, before, held, after, waited);
    return ok_forged && ok_dead;
}

struct b2_page {
    vm_address_t kva, uva, pa;
    uint64_t     region;
};

static int
b2_alloc(mach_port_t device_port, struct b2_page *pg)
{
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    kern_return_t          kr;

    memset(pg, 0, sizeof(*pg));
    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &pg->kva, &pg->uva, &pa_list,
                             &pa_cnt, &pg->region);
    if (kr == KERN_SUCCESS && pa_cnt == 1)
        pg->pa = pa_list[0];
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
    return kr == KERN_SUCCESS && pg->pa != 0;
}

static void
b2_free(mach_port_t device_port, struct b2_page *pg)
{
    if (pg->kva != 0)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, pg->kva, 4096);
    pg->kva = 0;
}

static kern_return_t
b2_hand(mach_port_t handle, uint64_t region, uint32_t type)
{
    struct uros_cap t;
    kern_return_t   kr;

    memset(&t, 0, sizeof(t));
    kr = cap_request(type, region,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &t);
    if (kr != KERN_SUCCESS)
        return kr;
    return ct_register_dma(handle, &t);
}

/* Fill the page with 0xA5, read 4 KiB into it: kr, and what +1080 holds. */
static kern_return_t
b2_read(mach_port_t handle, struct b2_page *pg, unsigned *magic, int *intact)
{
    io_buf_len_t  got = 0;
    vm_address_t  pa = pg->pa;
    kern_return_t kr;
    unsigned      i;

    memset((void *)pg->uva, 0xA5, 4096);
    kr = device_read_phys(handle, D_READ, 0, 4096, &pa, 1, &got);
    *magic = (unsigned)(((unsigned char *)pg->uva)[1080])
           | ((unsigned)(((unsigned char *)pg->uva)[1081]) << 8);
    *intact = 1;
    for (i = 0; i < 4096; i++)
        if (((unsigned char *)pg->uva)[i] != 0xA5)
            *intact = 0;
    return kr;
}

/*
 * [12b] A page no capability covers is refused before any DMA (#599).  A
 * fresh handle, handed nothing, reads into a page of this task's: the block
 * server must refuse it and the page must hold what it held.  Until every
 * client handed its buffers over, such a handle had its addresses passed
 * through untranslated, and the superblock landed in the page -- also under
 * --iommu, where this runs on virtio_blk0a, whose DMA QEMU never puts through
 * the IOMMU (#591).  Which of the server's lines appears is not asked.
 */
static int
a_page_nobody_granted_is_refused(mach_port_t device_port, mach_port_t part_port,
                                 const char *name)
{
    mach_port_t    h;
    struct b2_page r;
    kern_return_t  kr;
    unsigned       magic;
    int            intact, ok;

    h = b2_open(part_port, name);
    if (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) {
        printf("cap_test: [12b] WRONG — no handle or no page to try\n");
        b2_close(h);
        return 0;
    }
    kr = b2_read(h, &r, &magic, &intact);
    ok = kr != KERN_SUCCESS && intact;
    if (ok)
        printf("cap_test: [12b] a read into a page nobody granted refused "
               "(kr=%d), the page untouched\n", (int)kr);
    else
        printf("cap_test: [12b] WRONG — a read into a page nobody granted "
               "answered kr=%d, page %s, +1080 0x%x\n", (int)kr,
               /* not judged here (#839) */
               intact ? "untouched" : "WRITTEN", magic);
    b2_free(device_port, &r);
    b2_close(h);
    return ok;
}

/*
 * [19] A second client cannot spend the first one's capability.  Two handles
 * on one partition, each handed its own page; the second reads into the
 * first's page and must be refused with the page untouched, before and after
 * the first has read into it (a translation kept per controller would have
 * been primed by then); and each still reads its own.
 */
static int
a_capability_is_its_handles(mach_port_t device_port, mach_port_t part_port,
                            const char *name)
{
    mach_port_t    ha, hb;
    struct b2_page r1, r2;
    kern_return_t  k1, k2, k3, k4;
    unsigned       m1, m2, m3, m4;
    int            i1, i2, i3, i4, ok;

    ha = b2_open(part_port, name);
    hb = b2_open(part_port, name);
    if (ha == MACH_PORT_NULL || hb == MACH_PORT_NULL ||
        !b2_alloc(device_port, &r1) || !b2_alloc(device_port, &r2) ||
        b2_hand(ha, r1.region, RESOURCE_DMA_BUFFER) != KERN_SUCCESS ||
        b2_hand(hb, r2.region, RESOURCE_DMA_BUFFER) != KERN_SUCCESS) {
        printf("cap_test: [19] WRONG — %s is registered, and two handles "
               "and two handed pages were not all there (#591)\n", name);
        b2_close(ha);
        b2_close(hb);
        b2_free(device_port, &r1);
        b2_free(device_port, &r2);
        return 0;
    }

    k1 = b2_read(hb, &r1, &m1, &i1);		/* the other's page */
    k2 = b2_read(ha, &r1, &m2, &i2);		/* its own */
    k3 = b2_read(hb, &r1, &m3, &i3);		/* the other's, again */
    k4 = b2_read(hb, &r2, &m4, &i4);		/* its own */
    ok = k1 != KERN_SUCCESS && i1 && k2 == KERN_SUCCESS && m2 == 0xEF53u &&
         k3 != KERN_SUCCESS && i3 && k4 == KERN_SUCCESS && m4 == 0xEF53u;

    b2_close(ha);
    b2_close(hb);
    b2_free(device_port, &r1);
    b2_free(device_port, &r2);

    if (!ok) {
        printf("cap_test: [19] WRONG — %s: 2nd into 1st's page kr=%d (%s), "
               "1st kr=%d 0x%x, 2nd again kr=%d (%s), 2nd own kr=%d 0x%x\n",
               /* not judged here (#839) */
               name, (int)k1, i1 ? "untouched" : "WRITTEN", (int)k2, m2,
               (int)k3, i3 ? "untouched" : "WRITTEN", (int)k4, m4);
        return 0;
    }
    printf("cap_test: [19] %s: a second handle refused the first's page "
           "(kr=%d, kr=%d after the first read 0x%x), page untouched; own "
           "page 0x%x — a capability is its handle's\n", name, (int)k1,
           (int)k3, m2, m4);
    return 1;
}

/*
 * [20] Revoking a buffer's capability takes the device's mapping down.
 * Hand a page over, read into it (the grant is made then, on a machine that
 * confines devices), count the devices it is mapped for, revoke, count again:
 * 0.  And a read after the revocation is refused with the page untouched.
 * On a machine that confines nothing no mapping exists to take down, and the
 * count half says so rather than passing.
 */
static int
revoking_a_capability_takes_the_mapping_down(mach_port_t device_port,
                                             mach_port_t part_port,
                                             const char *name)
{
    mach_port_t     h;
    struct b2_page  r;
    struct uros_cap t;
    kern_return_t   kr, k1, k2, kr_rev, ku0, ku1;
    natural_t       users0 = 0, users1 = 0;
    unsigned        m1, m2;
    int             i1, i2, ok;

    memset(&t, 0, sizeof(t));
    h = b2_open(part_port, name);
    kr = (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) ? KERN_FAILURE
       : cap_request(RESOURCE_DMA_BUFFER, r.region,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &t);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(h, &t);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [20] WRONG — %s is registered, and no page was "
               "handed over (kr=%d) (#591)\n", name, (int)kr);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }

    k1 = b2_read(h, &r, &m1, &i1);
    ku0 = device_dma_region_users(device_port, r.region, &users0);
    kr_rev = cap_revoke(t.cap_id);
    ku1 = device_dma_region_users(device_port, r.region, &users1);
    k2 = b2_read(h, &r, &m2, &i2);
    b2_close(h);
    b2_free(device_port, &r);

    ok = k1 == KERN_SUCCESS && m1 == 0xEF53u && kr_rev == KERN_SUCCESS &&
         ku0 == KERN_SUCCESS && ku1 == KERN_SUCCESS && users1 == 0 &&
         k2 != KERN_SUCCESS && i2;
    if (!ok) {
        printf("cap_test: [20] WRONG — %s: read %d 0x%x, users %d/%u, revoke "
               "%d, users %d/%u, read after %d (page %s)\n", name, (int)k1,
               m1, (int)ku0, (unsigned)users0, (int)kr_rev, (int)ku1,
               /* not judged here (#839) */
               (unsigned)users1, (int)k2, i2 ? "untouched" : "WRITTEN");
        return 0;
    }
    if (users0 == 0)
        printf("cap_test: [20] %s: the mapping half NOT ASKED — no "
               "device mapping exists here (users 0); a read after the "
               "revocation refused (kr=%d), page untouched\n", name,
               (int)k2);
    else
        printf("cap_test: [20] %s: revoking the capability took the "
               "mapping down (users %u -> %u); a read after it refused "
               "(kr=%d), page untouched\n", name, (unsigned)users0,
               (unsigned)users1, (int)k2);
    return 1;
}

/*
 * [21] A handle holds four capabilities and refuses a fifth rather than
 * evicting one; the same one handed again replaces itself; a new handle
 * starts empty.
 */
static int
a_handle_refuses_rather_than_evicts(mach_port_t device_port,
                                    mach_port_t part_port, const char *name)
{
    mach_port_t     h, h2;
    struct b2_page  r;
    struct uros_cap t[5], lent[5];	/* #747: the same child, handed again */
    kern_return_t   kr[5], kr_again, kr_read, kr_new;
    unsigned        magic;
    int             intact, i, ok;

    h = b2_open(part_port, name);
    if (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) {
        printf("cap_test: [21] WRONG — %s is registered, and no handle or "
               "no page came (#591)\n", name);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }
    for (i = 0; i < 5; i++) {
        memset(&t[i], 0, sizeof(t[i]));
        kr[i] = cap_request(RESOURCE_DMA_BUFFER, r.region,
                            CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                            0, &t[i]);
        if (kr[i] == KERN_SUCCESS)
            kr[i] = ct_lend(h, &t[i], &lent[i]);
        if (kr[i] == KERN_SUCCESS)
            kr[i] = device_register_dma(h, (char *)&lent[i], sizeof(lent[i]));
    }
    kr_again = device_register_dma(h, (char *)&lent[0], sizeof(lent[0]));
    kr_read = b2_read(h, &r, &magic, &intact);
    b2_close(h);

    h2 = b2_open(part_port, name);
    kr_new = h2 == MACH_PORT_NULL ? KERN_FAILURE
           : ct_register_dma(h2, &t[4]);
    b2_close(h2);
    b2_free(device_port, &r);

    ok = kr[0] == 0 && kr[1] == 0 && kr[2] == 0 && kr[3] == 0 &&
         kr[4] == KERN_NO_SPACE && kr_again == 0 && kr_read == 0 &&
         magic == 0xEF53u && kr_new == 0;
    if (!ok) {
        printf("cap_test: [21] WRONG — %s: five on one handle %d %d %d %d "
               "%d, first again %d, read %d 0x%x, fifth on a new handle %d; "
               "want 0 0 0 0 %d, 0, 0 0xef53, 0\n", name, (int)kr[0],
               (int)kr[1], (int)kr[2], (int)kr[3], (int)kr[4],
               (int)kr_again, (int)kr_read, magic, (int)kr_new,
               (int)KERN_NO_SPACE);
        return 0;
    }
    printf("cap_test: [21] %s: four capabilities taken, the fifth refused "
           "(kr=%d), the first again 0, a read 0x%x, a new handle took the "
           "fifth — full refuses, never evicts\n", name, (int)kr[4], magic);
    return 1;
}

/*
 * [24] Only a DMA buffer's capability is taken for a buffer: a block-device
 * capability that carries the buffer's id is refused.
 */
static int
a_buffer_capability_is_a_buffers(mach_port_t device_port,
                                 mach_port_t part_port, const char *name)
{
    mach_port_t    h;
    struct b2_page r;
    kern_return_t  kr;

    h = b2_open(part_port, name);
    if (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) {
        printf("cap_test: [24] WRONG — %s is registered, and no handle or "
               "no page came (#591)\n", name);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }
    kr = b2_hand(h, r.region, RESOURCE_BLK_DEVICE);
    b2_close(h);
    b2_free(device_port, &r);

    if (kr == KERN_SUCCESS) {
        printf("cap_test: [24] WRONG — %s took a block-device capability "
               "carrying buffer %llu's id as that buffer's\n", name,
               (unsigned long long)r.region);
        return 0;
    }
    printf("cap_test: [24] %s refused a block-device capability carrying a "
           "buffer's id (kr=%d) — the kind is checked, not only the id\n",
           name, (int)kr);
    return 1;
}

/*
 * ── [26] A revoked buffer's kept translation is refused by the IOMMU (#537) ─
 *
 * Step 3: where the device is isolated the block server translates a handed
 * buffer once and keeps the table.  A revocation takes the kernel's grant down
 * at once, but reaches the block server as a notice, which can be read after
 * the next transfer -- and with ablations/537-blk-table-kept.patch is ignored.
 * Then the revoked buffer's translation is USED, and only the IOMMU stands
 * between the device and the page.  On ahci0a, the controller behind it
 * (virtio is passed through, #591): hand a page over, read into it, revoke,
 * read again.  The page must hold what it held and the grant must be gone;
 * the read must be refused.  Either the block server had forgotten the
 * translation (the notice came first: KERN_NO_ACCESS, the kernel not asked), or
 * it still held the capability and answered the revocation (CAP_ERR_REVOKED):
 * asked of the kernel, or -- with a kept translation -- found when the epoch
 * read after the transfer had moved, the device refused meanwhile by the IOMMU
 * ("iommu: ... REFUSED" in the kernel's log).  A read answered 0 is WRONG: the
 * controller's success for a transfer the IOMMU refused, reported to the
 * client -- the window ablations/537-blk-no-epoch.patch leaves open.
 */
static int
a_revoked_translation_is_refused(mach_port_t device_port, mach_port_t part_port,
                                 const char *name)
{
    mach_port_t     h;
    struct b2_page  r;
    struct uros_cap t;
    kern_return_t   kr, k1, k2, kr_rev, ku0, ku1;
    natural_t       users0 = 0, users1 = 0;
    unsigned        m1, m2;
    int             i1, i2, ok;

    memset(&t, 0, sizeof(t));
    h = b2_open(part_port, name);
    kr = (h == MACH_PORT_NULL || !b2_alloc(device_port, &r)) ? KERN_FAILURE
       : cap_request(RESOURCE_DMA_BUFFER, r.region,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0, &t);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(h, &t);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [26] WRONG — %s is registered, and no page was "
               "handed over (kr=%d) (#591)\n", name, (int)kr);
        b2_close(h);
        b2_free(device_port, &r);
        return 0;
    }

    k1 = b2_read(h, &r, &m1, &i1);
    ku0 = device_dma_region_users(device_port, r.region, &users0);
    kr_rev = cap_revoke(t.cap_id);
    ku1 = device_dma_region_users(device_port, r.region, &users1);
    k2 = b2_read(h, &r, &m2, &i2);
    b2_close(h);
    b2_free(device_port, &r);

    ok = k1 == KERN_SUCCESS && m1 == 0xEF53u && kr_rev == KERN_SUCCESS &&
         ku0 == KERN_SUCCESS && ku1 == KERN_SUCCESS && users1 == 0 && i2 &&
         k2 != KERN_SUCCESS;
    if (!ok) {
        printf("cap_test: [26] WRONG — %s: read %d 0x%x, users %d/%u, revoke "
               "%d, users %d/%u, read after %d (page %s)%s\n", name, (int)k1,
               m1, (int)ku0, (unsigned)users0, (int)kr_rev, (int)ku1,
               /* not judged here (#839) */
               (unsigned)users1, (int)k2, i2 ? "untouched" : "WRITTEN",
               k2 == KERN_SUCCESS && i2
               ? " — success reported for a transfer that wrote nothing" : "");
        return 0;
    }
    if (users0 == 0)
        printf("cap_test: [26] %s: NOT ASKED — the device is not "
               "confined here, so nothing is kept; a read after the "
               "revocation refused (kr=%d), page untouched (#537)\n", name,
               (int)k2);
    else if (k2 == CAP_ERR_REVOKED)
        printf("cap_test: [26] %s: after the revocation the grant was gone "
               "(users %u -> 0) and a read was answered with the revocation "
               "(kr=%d), page untouched — the block server still held the "
               "capability (#537)\n", name, (unsigned)users0, (int)k2);
    else
        printf("cap_test: [26] %s: after the revocation the grant was gone "
               "(users %u -> 0) and a read was refused (kr=%d), page "
               "untouched — the block server had forgotten the capability "
               "(#537)\n", name, (unsigned)users0, (int)k2);
    return 1;
}

/*
 * [69] A page that the disk read into comes back when it is freed (#1196).
 * Where no engine stands between the controller and memory, the kernel keeps a
 * freed page that was lent to the disk until the block server has said that the
 * controller is done with it, and meanwhile it counts among those its owner may
 * have.  So more pages than a task may have at once are lent, read into and
 * freed, one after another: a block server that does not answer leaves this
 * task without one part of the way.  Where an engine does stand there each
 * comes back by itself, and none is refused either.
 */
#define CT66_PAGES	24		/* a task may have 16 */

static int
pages_lent_to_the_disk_come_back(mach_port_t device_port, mach_port_t part_port,
                                 const char *name)
{
    mach_port_t    h = b2_open(part_port, name);
    struct b2_page r;
    kern_return_t  kr = h == MACH_PORT_NULL ? KERN_FAILURE : KERN_SUCCESS;
    unsigned       magic, n;
    int            intact, given = 1;

    for (n = 0; kr == KERN_SUCCESS && given && n < CT66_PAGES; n++) {
        given = b2_alloc(device_port, &r);
        if (!given)
            break;
        kr = b2_hand(h, r.region, RESOURCE_DMA_BUFFER);
        if (kr == KERN_SUCCESS)
            kr = b2_read(h, &r, &magic, &intact);
        b2_free(device_port, &r);
    }
    b2_close(h);
    if (kr != KERN_SUCCESS || !given) {
        printf("cap_test: [69] WRONG — %s: after %u pages lent to it, read into "
               "and freed, %s (kr=%d) (#1196)\n", name, n, !given
               ? "no more is given to this task: the block server has not said "
                 "that the disk is done with them" : "one was not read into",
               (int)kr);
        return 0;
    }
    printf("cap_test: [69] %s: %u pages lent to it, read into and freed one "
           "after another, and none refused to this task, which may have 16 at "
           "once (#1196)\n", name, n);
    return 1;
}

/*
 * ── [27] A handle moves data only the way it was opened (#614) ─────────────
 *
 * A read-only block capability opens D_READ, and the same capability is
 * refused a D_READ | D_WRITE open: the open asks the token for what the mode
 * needs.  The D_READ handle reads, and is refused by each of the four ways
 * of writing -- copying, batched, physical, and inband, which is a stub
 * today.  The mirror: a write-only capability's D_WRITE handle is refused
 * both ways of reading.
 *
 * ⚠️ The writes go to the scratch block of a disk [14] may write, and each
 * carries the block's own bytes, read just before.  Should a check be
 * missing (ablations/614-no-mode-check.patch) the write lands and changes
 * nothing, and the arm says WRONG for its having been accepted.  The opens
 * and the mirror write nothing and run on every disk.
 */
#define CT27_BYTES	4096u

/* A block capability for `ops' and an open for `mode' with it: the open's
 * answer, or *no_cap set when cap_server gave no capability at all. */
static kern_return_t
ct27_open(mach_port_t part_port, const char *name, uint32_t ops,
          dev_mode_t mode, mach_port_t *handle, int *no_cap)
{
    struct uros_cap  tok;
    security_token_t null_sec = { { 0, 0 } };
    char             blob[CAP_TOKEN_MAX];

    *handle = MACH_PORT_NULL;
    *no_cap = 0;
    if (cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name), ops, 0, &tok)
        != KERN_SUCCESS) {
        *no_cap = 1;
        return KERN_FAILURE;
    }
    memcpy(blob, &tok, sizeof(tok));
    return device_open_cap(part_port, MACH_PORT_NULL, mode, null_sec,
                           (char *)name, blob,
                           (mach_msg_type_number_t)sizeof(tok), handle);
}

static void
ct27_close(mach_port_t handle)
{
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
}

/* One scatter-gather page handed over to `handle', for the physical paths. */
static kern_return_t
ct27_buffer(mach_port_t device_port, mach_port_t handle, vm_address_t *kva,
            vm_address_t **pa_list, mach_msg_type_number_t *pa_cnt)
{
    struct uros_cap buf_cap;
    vm_address_t    uva = 0;
    uint64_t        region_id = 0;
    kern_return_t   kr;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), kva, &uva, pa_list, pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS)
        return kr;
    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
                     &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    return kr;
}

static void
ct27_buffer_free(mach_port_t device_port, vm_address_t kva,
                 vm_address_t *pa_list, mach_msg_type_number_t pa_cnt)
{
    if (kva != 0)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
}

/* Each way of writing, offered the block's own bytes: none may be taken.
 * `block' is the last page of the partition scratch_target() chose (#596). */
static int
ct27_read_only_writes_nothing(mach_port_t device_port, mach_port_t h,
                              const char *name, recnum_t block)
{
    io_buf_ptr_t           data = NULL;
    mach_msg_type_number_t cnt = 0;
    io_buf_len_t           wr = 0, got = 0;
    recnum_t               rec = block;
    unsigned32             size = CT27_BYTES;
    vm_address_t           kva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    kern_return_t          kr;
    int                    ok = 1;

    kr = device_read(h, D_READ, block, CT27_BYTES, &data, &cnt);
    if (kr != KERN_SUCCESS || cnt != CT27_BYTES) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle could not read "
               "the scratch block (kr=%d, %u bytes)\n", name, (int)kr,
               (unsigned)cnt);
        if (kr == KERN_SUCCESS && data != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        return 0;
    }

    kr = device_write(h, D_WRITE, block, data, cnt, &wr);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u bytes "
               "through device_write\n", name, (unsigned)wr);
        ok = 0;
    }
    kr = device_write_batch(h, D_WRITE, &rec, 1, &size, 1, data, cnt, &wr);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u bytes "
               "through device_write_batch\n", name, (unsigned)wr);
        ok = 0;
    }
    kr = device_write_inband(h, D_WRITE, block, (const char *)data,
                             IO_INBAND_MAX, &wr);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u bytes "
               "through device_write_inband\n", name, (unsigned)wr);
        ok = 0;
    }
    (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);

    kr = ct27_buffer(device_port, h, &kva, &pa_list, &pa_cnt);
    if (kr == KERN_SUCCESS)
        kr = device_read_phys(h, D_READ, block, CT27_BYTES, pa_list,
                              pa_cnt, &got);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_READ handle could not read "
               "the scratch block into a page it handed over (kr=%d), so "
               "the physical write was not offered\n", name, (int)kr);
        ok = 0;
    } else {
        kr = device_write_phys(h, D_WRITE, block, CT27_BYTES,
                               pa_list, pa_cnt, &got);
        if (kr == KERN_SUCCESS) {
            printf("cap_test: [27] WRONG — %s: a D_READ handle wrote %u "
                   "bytes through device_write_phys\n", name, (unsigned)got);
            ok = 0;
        }
    }
    ct27_buffer_free(device_port, kva, pa_list, pa_cnt);
    return ok;
}

/* The mirror: a write-only handle reads nothing, either way. */
static int
ct27_write_only_reads_nothing(mach_port_t device_port, mach_port_t h,
                              const char *name)
{
    io_buf_ptr_t           data = NULL;
    mach_msg_type_number_t cnt = 0;
    io_buf_len_t           got = 0;
    vm_address_t           kva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    kern_return_t          kr;
    int                    ok = 1;

    kr = device_read(h, D_READ, SCRATCH_BLOCK, CT27_BYTES, &data, &cnt);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_WRITE handle read %u bytes "
               "through device_read\n", name, (unsigned)cnt);
        if (data != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        ok = 0;
    }

    kr = ct27_buffer(device_port, h, &kva, &pa_list, &pa_cnt);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a D_WRITE handle could not hand a "
               "page over (kr=%d), so the physical read was not offered\n",
               name, (int)kr);
        ok = 0;
    } else {
        kr = device_read_phys(h, D_READ, SCRATCH_BLOCK, CT27_BYTES, pa_list,
                              pa_cnt, &got);
        if (kr == KERN_SUCCESS) {
            printf("cap_test: [27] WRONG — %s: a D_WRITE handle read %u "
                   "bytes through device_read_phys\n", name, (unsigned)got);
            ok = 0;
        }
    }
    ct27_buffer_free(device_port, kva, pa_list, pa_cnt);
    return ok;
}

/* The four writes, through a read-only handle of its own on the partition
 * scratch_target() chose, at that partition's last page (#596). */
static int
ct27_writes_offered(mach_port_t device_port, mach_port_t tport,
                    const char *tname)
{
    mach_port_t   h = MACH_PORT_NULL;
    recnum_t      block = 0;
    int           no_cap = 0, ok;
    kern_return_t kr;

    kr = ct27_open(tport, tname, CAP_OP_BLK_READ, D_READ, &h, &no_cap);
    if (no_cap || kr != KERN_SUCCESS || h == MACH_PORT_NULL) {
        printf("cap_test: [27] WRONG — %s: no read-only handle to offer the "
               "writes through (kr=%d%s)\n", tname, (int)kr,
               no_cap ? ", no capability" : "");
        return 0;
    }
    if (!ct_last_block(h, &block)) {
        printf("cap_test: [27] WRONG — %s did not say its size, so it has no "
               "last page to offer the writes at (#596)\n", tname);
        ct27_close(h);
        return 0;
    }
    ok = ct27_read_only_writes_nothing(device_port, h, tname, block);
    ct27_close(h);
    return ok;
}

static int
a_handle_moves_data_only_its_way(mach_port_t device_port,
                                 mach_port_t part_port, const char *name,
                                 mach_port_t tport, const char *tname)
{
    mach_port_t   rh = MACH_PORT_NULL, both = MACH_PORT_NULL;
    mach_port_t   wh = MACH_PORT_NULL;
    int           no_cap = 0, ok = 1;
    kern_return_t kr;

    kr = ct27_open(part_port, name, CAP_OP_BLK_READ, D_READ, &rh, &no_cap);
    if (no_cap) {
        printf("cap_test: [27] WRONG — %s is registered, and no read-only "
               "block capability was given for it (#591)\n", name);
        return 0;
    }
    if (kr != KERN_SUCCESS || rh == MACH_PORT_NULL) {
        printf("cap_test: [27] WRONG — %s: a read-only capability was "
               "refused a D_READ open (kr=%d)\n", name, (int)kr);
        return 0;
    }

    kr = ct27_open(part_port, name, CAP_OP_BLK_READ, D_READ | D_WRITE, &both,
                   &no_cap);
    if (kr == KERN_SUCCESS) {
        printf("cap_test: [27] WRONG — %s: a read-only capability opened "
               "D_READ | D_WRITE\n", name);
        ct27_close(both);
        ok = 0;
    }

    /*
     * The writes only where [14] may write, the partition scratch_target()
     * chose (#596): should a check be missing they land, and they used to
     * land in ext_server's root.  The opens and the mirror below write
     * nothing, so they run on every candidate.
     */
    if (tport == MACH_PORT_NULL)
        printf("cap_test: [27] %s: no partition of this disk is free for "
               "writes, as [14]'s line says — the four writes are not "
               "offered, a missing check would let them through (#596)\n",
               name);
    else if (!ct27_writes_offered(device_port, tport, tname))
        ok = 0;
    ct27_close(rh);

    kr = ct27_open(part_port, name, CAP_OP_BLK_WRITE, D_WRITE, &wh, &no_cap);
    if (no_cap) {
        printf("cap_test: [27] WRONG — %s: no write-only block capability, "
               "so the mirror did not run\n", name);
        ok = 0;
    } else if (kr != KERN_SUCCESS || wh == MACH_PORT_NULL) {
        printf("cap_test: [27] WRONG — %s: a write-only capability was "
               "refused a D_WRITE open (kr=%d)\n", name, (int)kr);
        ok = 0;
    } else {
        if (!ct27_write_only_reads_nothing(device_port, wh, name))
            ok = 0;
        ct27_close(wh);
    }

    if (ok && tport != MACH_PORT_NULL)
        printf("cap_test: [27] %s: a read-only capability opened D_READ and "
               "not D_READ | D_WRITE; on %s one read, and was refused by each "
               "way of writing -- copying, batched, physical, inband; a "
               "write-only one was refused both ways of reading (#614)\n",
               name, tname);
    else if (ok)
        printf("cap_test: [27] %s: a read-only capability opened D_READ and "
               "not D_READ | D_WRITE; a write-only one was refused both ways "
               "of reading -- the writes are offered on a disk that may take "
               "them (#614)\n", name);
    return ok;
}

/*
 * ── [36] A handle stays inside its partition (#711) ─────────────────────
 *
 * Requests outside the partition, through a handle that may read and write
 * it, on every path the block server has -- device_read, device_write,
 * device_write_batch, device_read_phys, device_write_phys -- each with a block
 * number just past the partition's end and with one that wraps: 2^32 - 128,
 * which with 136 sectors sums to 8 in 32 bits, the sum the server used to
 * check.  Each must be answered D_INVALID_SIZE, the server's refusal of a
 * range.  Anything else is WRONG, an I/O error included: that is the disk
 * refusing what the server let through.
 *
 * ⚠️ Where a tree without the check would write: the number past the end,
 * past the end of the disk, as the partition is its disk's last; the wrapped
 * one 128 sectors before the partition, which on x86-64's first AHCI disk is
 * the megabyte no partition holds before `c' (make-disk-x86_64.sh).  So the
 * writes are offered there only, on x86-64's ahci0c; elsewhere the reads
 * alone, and the line says so.  The writes carry zeros.
 */
#define CT36_BACK	128u			/* how far before the start */
#define CT36_SECTS	(CT36_BACK + 8u)	/* + CT36_BACK sums to 8 */
#define CT36_BYTES	(CT36_SECTS * 512u)
#define CT36_PAGES	((CT36_BYTES + 4095u) / 4096u)

/* The partition's sectors, asked through `h' (DEV_GET_SIZE): 1, or 0. */
static int
ct36_sectors(mach_port_t h, recnum_t *sectors)
{
    int                    info[DEV_GET_SIZE_COUNT];
    mach_msg_type_number_t cnt = DEV_GET_SIZE_COUNT;

    if (device_get_status(h, DEV_GET_SIZE, (dev_status_t)info, &cnt)
            != KERN_SUCCESS || cnt < DEV_GET_SIZE_COUNT
        || info[DEV_GET_SIZE_RECORD_SIZE] != 512
        || info[DEV_GET_SIZE_DEVICE_SIZE] < 4096)
        return 0;
    *sectors = (recnum_t)(info[DEV_GET_SIZE_DEVICE_SIZE] / 512);
    return 1;
}

/* One request's answer: 1 when it is the range's refusal, else said. */
static int
ct36_refused(kern_return_t kr, const char *path, const char *which,
             const char *name)
{
    if (kr == D_INVALID_SIZE)
        return 1;
    printf("cap_test: [36] WRONG — %s: %s at a block number %s was answered "
           "%d, not D_INVALID_SIZE (#711)\n", name, path, which, (int)kr);
    return 0;
}

/* CT36_PAGES scatter-gather pages handed over to `handle', as ct27_buffer(). */
static kern_return_t
ct36_buffer(mach_port_t device_port, mach_port_t handle, vm_address_t *kva,
            vm_address_t **pa_list, mach_msg_type_number_t *pa_cnt)
{
    struct uros_cap buf_cap;
    vm_address_t    uva = 0;
    uint64_t        region_id = 0;
    kern_return_t   kr;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, CT36_PAGES,
                             mach_task_self(), kva, &uva, pa_list, pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS)
        return kr;
    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
                     &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    return kr;
}

static int
a_handle_stays_inside_its_partition(mach_port_t device_port,
                                    mach_port_t tport, const char *tname)
{
    mach_port_t            h = MACH_PORT_NULL;
    recnum_t               sectors = 0, rec[2];
    const char            *which[2] = { "past its end", "that wraps" };
    io_buf_len_t           len[2] = { 4096, (io_buf_len_t)CT36_BYTES };
    vm_address_t           zeros = 0, kva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    int                    no_cap = 0, writes = 0, ok = 1, i;
    unsigned               asked = 0;
    kern_return_t          kr;

#if defined(__x86_64__)
    writes = strcmp(tname, "ahci0c") == 0;
#endif
    kr = ct27_open(tport, tname, CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
                   D_READ | D_WRITE, &h, &no_cap);
    if (no_cap || kr != KERN_SUCCESS || h == MACH_PORT_NULL) {
        printf("cap_test: [36] WRONG — %s: no handle that may read and write "
               "it to ask with (kr=%d%s)\n", tname, (int)kr,
               no_cap ? ", no capability" : "");
        return 0;
    }
    if (!ct36_sectors(h, &sectors)) {
        printf("cap_test: [36] WRONG — %s did not say its size in 512-byte "
               "sectors, so nothing is past its end to ask for\n", tname);
        ct27_close(h);
        return 0;
    }
    rec[0] = sectors;
    rec[1] = (recnum_t)(0u - CT36_BACK);

    for (i = 0; i < 2; i++) {
        io_buf_ptr_t           data = NULL;
        mach_msg_type_number_t cnt = 0;

        kr = device_read(h, D_READ, rec[i], len[i], &data, &cnt);
        if (kr == KERN_SUCCESS && data != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
        ok &= ct36_refused(kr, "device_read", which[i], tname);
        asked++;
    }
    kr = ct36_buffer(device_port, h, &kva, &pa_list, &pa_cnt);
    if (kr != KERN_SUCCESS || pa_cnt < CT36_PAGES) {
        printf("cap_test: [36] WRONG — %s: no %u pages for the physical paths "
               "(kr=%d, %u pages)\n", tname, CT36_PAGES, (int)kr,
               (unsigned)pa_cnt);
        ok = 0;
    } else
        for (i = 0; i < 2; i++) {
            io_buf_len_t got = 0;

            kr = device_read_phys(h, D_READ, rec[i], len[i], pa_list,
                                  i == 0 ? 1 : CT36_PAGES, &got);
            ok &= ct36_refused(kr, "device_read_phys", which[i], tname);
            asked++;
        }

    if (writes && vm_allocate(mach_task_self(), &zeros, CT36_BYTES, TRUE)
                      != KERN_SUCCESS) {
        printf("cap_test: [36] WRONG — %s: no buffer for the writes\n", tname);
        writes = 0;
        ok = 0;
    }
    for (i = 0; writes && i < 2; i++) {
        io_buf_len_t wr = 0;
        unsigned32   size = 4096;
        recnum_t     r = rec[i];

        kr = device_write(h, D_WRITE, rec[i], (io_buf_ptr_t)zeros,
                          (mach_msg_type_number_t)len[i], &wr);
        ok &= ct36_refused(kr, "device_write", which[i], tname);
        kr = device_write_batch(h, D_WRITE, &r, 1, &size, 1,
                                (io_buf_ptr_t)zeros, 4096, &wr);
        ok &= ct36_refused(kr, "device_write_batch", which[i], tname);
        asked += 2;
        if (pa_cnt >= CT36_PAGES) {
            kr = device_write_phys(h, D_WRITE, rec[i], len[i], pa_list,
                                   i == 0 ? 1 : CT36_PAGES, &wr);
            ok &= ct36_refused(kr, "device_write_phys", which[i], tname);
            asked++;
        }
    }
    /*
     * And a batch entry inside the partition that is not a whole number of
     * sectors: an entry is written as whole sectors from its own offset, so
     * the server's fallback read past it, into the page after the client's
     * data when that ended near a page's end.  Refused as a size; without the
     * check the AHCI module writes it padded, to c's first sector, the boot
     * block an ext2 partition leaves unused.
     */
    if (writes) {
        io_buf_len_t wr = 0;
        unsigned32   size = 100;
        recnum_t     r = 0;

        kr = device_write_batch(h, D_WRITE, &r, 1, &size, 1,
                                (io_buf_ptr_t)zeros, 4096, &wr);
        ok &= ct36_refused(kr, "device_write_batch of 100 bytes", "inside it",
                           tname);
        asked++;
    }
    if (zeros != 0)
        (void)vm_deallocate(mach_task_self(), zeros, CT36_BYTES);
    if (kva != 0)
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva,
                              CT36_PAGES * 4096);
    if (pa_list != NULL)
        (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                            pa_cnt * sizeof(vm_address_t));
    ct27_close(h);

    if (ok && writes)
        printf("cap_test: [36] %s: %u requests outside its %u sectors, past "
               "its end and at a block number that wraps, on every path -- "
               "read, write, batch, both physical ones -- and a batch entry "
               "of part of a sector, each refused (#711)\n", tname, asked,
               (unsigned)sectors);
    else if (ok)
        printf("cap_test: [36] %s: %u reads outside its %u sectors, past its "
               "end and at a block number that wraps, copying and physical, "
               "each refused as a range -- the writes are offered on x86-64's "
               "ahci0c only, where a missing check would land them in a "
               "megabyte nobody holds (#711)\n", tname, asked,
               (unsigned)sectors);
    return ok;
}

/*
 * ── [25] Many pages in one request (#537) ─────────────────────────────
 *
 * Every physical request the bundle made was one page -- 649 of 649 lines of
 * the block server's counter, on both targets (02/10): ext_server's only
 * physical read is a page-cache miss, and its readahead reads by copy.  #537's
 * batched ask is for requests of many pages, so this makes them: a 32-page
 * buffer handed to the block server, read into 64 times at 64 places, 128 KB
 * a request, every page compared with what a copying read of the same blocks
 * returns -- an answer that put a page in the wrong place, or a page in none,
 * is WRONG here.  The block server says what the asking cost on this handle:
 * at 1024 and 2048 pages, and when it closes.
 */
#define CT25_PAGES	32
#define CT25_ROUNDS	64

static int
many_pages_in_one_request(mach_port_t device_port, mach_port_t part_port,
                          const char *name)
{
    struct uros_cap        tok, buf_cap;
    security_token_t       null_sec = { { 0, 0 } };
    char                   blob[CAP_TOKEN_MAX];
    mach_port_t            handle = MACH_PORT_NULL;
    kern_return_t          kr = KERN_SUCCESS;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    io_buf_len_t           got = 0;
    uint64_t               region_id = 0;
    const unsigned         bytes = CT25_PAGES * 4096;
    unsigned               r, p, bad_page = 0, done = 0;
    int                    ok = 0;

    /*
     * Read-only, as this arm only reads.  It asked READ | WRITE until #614:
     * ds_device_open_cap() asked every token for both whatever the mode.
     */
    kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                     CAP_OP_BLK_READ, 0, &tok);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [25] WRONG — %s is registered and no block "
               "capability was given for it (kr=%d) (#591)\n", name, (int)kr);
        return 0;
    }
    memcpy(blob, &tok, sizeof(tok));
    kr = device_open_cap(part_port, MACH_PORT_NULL, D_READ, null_sec,
                         (char *)name, blob,
                         (mach_msg_type_number_t)sizeof(tok), &handle);
    if (kr != KERN_SUCCESS || handle == MACH_PORT_NULL) {
        printf("cap_test: [25] WRONG — %s is registered and refused the "
               "open (kr=%d) (#591)\n", name, (int)kr);
        return 0;
    }

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, CT25_PAGES,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != CT25_PAGES) {
        printf("cap_test: [25] WRONG — no %u-page buffer to read %s into "
               "(kr=%d, %u pages) (#591)\n", CT25_PAGES, name, (int)kr,
               (unsigned)pa_cnt);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        (void)device_close(handle);
        (void)mach_port_deallocate(mach_task_self(), handle);
        return 0;
    }

    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                     0, &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [25] WRONG — %s: the buffer was not handed over "
               "(kr=%d) (#591)\n", name, (int)kr);
        goto out;
    }

    for (r = 0; r < CT25_ROUNDS; r++) {
        recnum_t rec = (recnum_t)(r * (bytes / 512));
        io_buf_ptr_t copy = NULL;
        mach_msg_type_number_t copied = 0;

        /* A fill of its own each round: last round's bytes cannot pass. */
        memset((void *)uva, (int)((r & 0xFF) ^ 0x5A), bytes);
        got = 0;
        kr = device_read_phys(handle, D_READ, rec, bytes, pa_list, pa_cnt,
                              &got);
        if (kr != KERN_SUCCESS || got != bytes)
            break;
        kr = device_read(handle, D_READ, rec, bytes, &copy, &copied);
        if (kr != KERN_SUCCESS || copied != bytes) {
            if (copy != NULL && copied > 0)
                (void)vm_deallocate(mach_task_self(), (vm_offset_t)copy,
                                    copied);
            break;
        }
        for (p = 0; p < CT25_PAGES; p++)
            if (memcmp((char *)uva + p * 4096, (char *)copy + p * 4096,
                       4096) != 0)
                break;
        (void)vm_deallocate(mach_task_self(), (vm_offset_t)copy, copied);
        if (p != CT25_PAGES) {
            bad_page = p;
            break;
        }
        done++;
    }

    if (done == CT25_ROUNDS) {
        printf("cap_test: [25] %s: %u reads of %u pages each, every page "
               "what a copying read of the same blocks returns — the block "
               "server's lines for this handle say what asking cost (#537)\n",
               name, CT25_ROUNDS, CT25_PAGES);
        ok = 1;
    } else if (kr != KERN_SUCCESS || got != bytes)
        printf("cap_test: [25] WRONG — %s: read %u of %u refused or short "
               "(kr=%d, %u of %u bytes)\n", name, done + 1, CT25_ROUNDS,
               (int)kr, (unsigned)got, bytes);
    else
        printf("cap_test: [25] WRONG — %s: read %u of %u put page %u where a "
               "copying read of the same blocks disagrees\n", name, done + 1,
               CT25_ROUNDS, bad_page);

out:
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, bytes);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
    return ok;
}

/*
 * #712: the list's shape, which both drivers take on trust (block_device.c,
 * blk_phys_list()).  The buffer is two contiguous pages, so that whatever
 * crosses a page boundary lands in this task's memory, where it can be seen.
 *
 * - An address 0x800 into the first page, asked for 4096 bytes, is refused:
 *   D_INVALID_SIZE, before the kernel is asked, with the second page as it
 *   was.  Accepted, its last 0x800 bytes land in the second page -- which,
 *   were the buffer not contiguous, could be anybody's.
 * - Both pages for 4096 bytes, one page more than the bytes, is served from
 *   the first page, and the controller answers a read after it.  virtio built
 *   a descriptor of length 0 for the second page, and QEMU marks a device
 *   broken at that: every request after it timed out, the next read too.
 */
static int
ct14_list_shape(mach_port_t device_port, mach_port_t handle, const char *name)
{
    struct uros_cap        buf_cap;
    vm_address_t           kva = 0, uva = 0, pa = 0, pages[2];
    uint64_t               region_id = 0;
    io_buf_len_t           got = 0, again = 0;
    kern_return_t          kr, kr2;
    unsigned char         *second;
    unsigned int           i, landed = 0;
    unsigned               magic;
    int                    ok = 0;

    kr = device_dma_alloc(device_port, DEVICE_DMA_NO_BDF, 8192, &kva, &pa,
                          &region_id);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — no buffer of two contiguous pages to "
               "ask %s with (kr=%d) (#712)\n", name, (int)kr);
        return 0;
    }
    kr = device_dma_map_user(device_port, kva, 8192, mach_task_self(), &uva);
    if (kr == KERN_SUCCESS) {
        memset(&buf_cap, 0, sizeof(buf_cap));
        kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                         CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                         0, &buf_cap);
    }
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s: the buffer of two contiguous pages "
               "was not mapped or not handed over (kr=%d) (#712)\n",
               name, (int)kr);
        (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 8192);
        return 0;
    }
    second = (unsigned char *)uva + 4096;

    /* An address 0x800 into the first page, and a page's worth of bytes. */
    memset((void *)uva, 0xA5, 8192);
    pages[0] = pa + 0x800;
    kr = device_read_phys(handle, D_READ, 0, 4096, pages, 1, &got);
    for (i = 0; i < 4096; i++)
        if (second[i] != 0xA5)
            landed++;
    if (kr != D_INVALID_SIZE || landed != 0) {
        printf("cap_test: [14] WRONG — %s answered kr=%d (%u bytes read) to "
               "an address 0x800 into its page for 4096 bytes, not "
               "D_INVALID_SIZE, and %u bytes of the page after the buffer's "
               "first changed: the transfer was not refused, and what crosses "
               "a page boundary lands in the next physical page (#712)\n",
               name, (int)kr, (unsigned)got, landed);
    } else {
        printf("cap_test: [14] %s refused an address 0x800 into its page "
               "(D_INVALID_SIZE), and the page after it is as it was — a "
               "list's addresses are page-aligned (#712)\n", name);

        /* Both pages, and one page's worth of bytes. */
        memset((void *)uva, 0, 8192);
        pages[0] = pa;
        pages[1] = pa + 4096;
        got = 0;
        kr = device_read_phys(handle, D_READ, 0, 4096, pages, 2, &got);
        magic = (unsigned)(((unsigned char *)uva)[1080])
              | ((unsigned)(((unsigned char *)uva)[1081]) << 8);
        kr2 = device_read_phys(handle, D_READ, 0, 4096, pages, 1, &again);

        if (kr != KERN_SUCCESS || got != 4096 || magic != 0xEF53u)
            printf("cap_test: [14] WRONG — %s did not serve 4096 bytes "
                   "through a list one page longer than them: kr=%d, %u "
                   "bytes, +1080 holds 0x%x rather than 0xef53 (#712)\n",
                   name, (int)kr, (unsigned)got, magic);
        else if (kr2 != KERN_SUCCESS || again != 4096)
            printf("cap_test: [14] WRONG — %s served a list one page longer "
                   "than its bytes, and then did not answer a plain read "
                   "(kr=%d, %u bytes): the controller stopped after it "
                   "(#712)\n", name, (int)kr2, (unsigned)again);
        else {
            io_buf_ptr_t           data = NULL;
            mach_msg_type_number_t cnt = 0;
            kern_return_t          n1, n2, n3;

            printf("cap_test: [14] %s read 4096 bytes through a list one page "
                   "longer than them, from the first page, and answered the "
                   "next read — the list is trimmed to the bytes (#712)\n",
                   name);

            /*
             * And a count of -1, on the paths whose count is signed: rounded
             * up in unsigned arithmetic it was 0 sectors, which every range
             * passes (#711).  device_write's and the batch's counts are MIG's
             * own, unsigned.
             */
            n1 = device_read(handle, D_READ, 0, (io_buf_len_t)-1, &data, &cnt);
            if (n1 == KERN_SUCCESS && data != NULL && cnt != 0)
                (void)vm_deallocate(mach_task_self(), (vm_address_t)data, cnt);
            n2 = device_read_phys(handle, D_READ, 0, (io_buf_len_t)-1, pages,
                                  1, &got);
            n3 = device_write_phys(handle, D_WRITE, 0, (io_buf_len_t)-1, pages,
                                   1, &got);
            if (n1 != D_INVALID_SIZE || n2 != D_INVALID_SIZE
                || n3 != D_INVALID_SIZE)
                printf("cap_test: [14] WRONG — %s answered a count of -1 with "
                       "kr=%d (device_read), %d (device_read_phys) and %d "
                       "(device_write_phys), not D_INVALID_SIZE on each "
                       "(#712)\n", name, (int)n1, (int)n2, (int)n3);
            else {
                printf("cap_test: [14] %s refused a count of -1 on "
                       "device_read, device_read_phys and device_write_phys, "
                       "D_INVALID_SIZE each (#712)\n", name);
                ok = 1;
            }
        }
    }

    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 8192);
    return ok;
}

static int
the_bytes_must_fit_the_pages(mach_port_t device_port, mach_port_t part_port,
                             const char *name)
{
    struct uros_cap        tok, buf_cap;
    security_token_t       null_sec = { { 0, 0 } };
    char                   blob[CAP_TOKEN_MAX];
    mach_port_t            handle = MACH_PORT_NULL;
    kern_return_t          kr;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    io_buf_len_t           got = 0;
    uint64_t               region_id = 0;
    unsigned               magic;
    int                    ok = 0;

    /*
     * 🔴 A REFUSAL HERE IS WRONG, NOT AN ARM THAT DID NOT RUN (#591).  The
     * partition is registered -- an absent one never reaches this function --
     * so a capability, an open or a page refused is the path failing.  Each of
     * these said "DID NOT RUN" and returned success, and an arm that never ran
     * read as one that passed.
     */
    kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(name),
                     CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s is registered and no block "
               "capability was given for it (kr=%d)\n", name, (int)kr);
        return 0;
    }

    memcpy(blob, &tok, sizeof(tok));
    kr = device_open_cap(part_port, MACH_PORT_NULL, D_READ | D_WRITE,
                         null_sec, (char *)name, blob,
                         (mach_msg_type_number_t)sizeof(tok), &handle);
    if (kr != KERN_SUCCESS || handle == MACH_PORT_NULL) {
        printf("cap_test: [14] WRONG — %s is registered and refused the "
               "open (kr=%d)\n", name, (int)kr);
        return 0;
    }

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != 1) {
        printf("cap_test: [14] WRONG — no scatter-gather page to read %s "
               "into (kr=%d, %u pages)\n", name, (int)kr, (unsigned)pa_cnt);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        (void)device_close(handle);
        (void)mach_port_deallocate(mach_task_self(), handle);
        return 0;
    }

    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE,
                     0, &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s: the buffer was not handed "
               "over (kr=%d)\n", name, (int)kr);
        goto out;
    }

    /* One page, one page's worth of bytes: the request that fits. */
    memset((void *)uva, 0, 4096);
    kr = device_read_phys(handle, D_READ, 0, 4096, pa_list, pa_cnt, &got);
    magic = (unsigned)(((unsigned char *)uva)[1080])
          | ((unsigned)(((unsigned char *)uva)[1081]) << 8);

    if (kr != KERN_SUCCESS || got != 4096 || magic != 0xEF53u) {
        printf("cap_test: [14] WRONG — %s refused a request its pages DO "
               "cover: kr=%d, %u bytes, +1080 holds 0x%x rather than "
               "0xef53\n", name, (int)kr, (unsigned)got, magic);
        goto out;
    }
    printf("cap_test: [14] %s moved 4096 bytes into one page — the covered "
           "request works, so a refusal below is about the size and not "
           "about the path\n", name);

    /*
     * Two pages' worth of bytes, one page offered.  The drive would be told
     * to move sixteen sectors into a table describing four thousand bytes.
     */
    memset((void *)uva, 0, 4096);
    got = 0;
    kr = device_read_phys(handle, D_READ, 0, 8192, pa_list, pa_cnt, &got);

    if (kr == KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s accepted 8192 bytes into %u page "
               "and reported %u bytes read: the transfer that happened is "
               "smaller than the one that was asked for\n",
               name, (unsigned)pa_cnt, (unsigned)got);
        goto out;
    }

    printf("cap_test: [14] %s refused 8192 bytes into %u page (kr=%d) — the "
           "page list has to cover the byte count\n",
           name, (unsigned)pa_cnt, (int)kr);
    ok = ct14_list_shape(device_port, handle, name);	/* #712 */

out:
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
    return ok;
}

/*
 * ── [14]'s write half, on the partition scratch_target() chose ────────────
 *
 * The refusal above is the same code on both paths, but the ADDRESSES are
 * not: the read half maps every page through the kernel before handing it to
 * the controller and the write half did not, so only a transfer that actually
 * happens can tell whether the write half is speaking the same language.
 * Read and write must agree about one block, which needs no oracle outside
 * the pair.
 *
 * 🔴 AND THE BLOCK IS PUT BACK WHENEVER A WRITE WAS ASKED FOR (#596).  The put
 * back was skipped when the write was refused or short -- a short write may
 * have written some of it -- and its own result was thrown away.  Now it runs
 * after every write asked for, and is read again: a block that does not read
 * as it did before the test is WRONG, and says it may still hold the pattern.
 */

/* Read, write the pattern, read back, put back, read again: 1 or 0. */
static int
ct14_write_and_put_back(mach_port_t device_port, mach_port_t handle,
                        const char *tname, recnum_t block)
{
    static unsigned char   saved[4096];
    struct uros_cap        buf_cap;
    vm_address_t           kva = 0, uva = 0;
    vm_address_t          *pa_list = NULL;
    mach_msg_type_number_t pa_cnt = 0;
    uint64_t               region_id = 0;
    io_buf_len_t           got = 0, wrote = 0, put = 0;
    kern_return_t          kr, wkr, pkr;
    unsigned int           i;
    int                    same = 1, back = 1, ok = 0;

    kr = device_dma_alloc_sg(device_port, DEVICE_DMA_NO_BDF, 1,
                             mach_task_self(), &kva, &uva, &pa_list, &pa_cnt,
                             &region_id);
    if (kr != KERN_SUCCESS || pa_cnt != 1) {
        printf("cap_test: [14] WRONG — no scatter-gather page to write %s "
               "through (kr=%d, %u pages)\n", tname, (int)kr,
               (unsigned)pa_cnt);
        if (pa_list != NULL)
            (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                                pa_cnt * sizeof(vm_address_t));
        return 0;
    }
    memset(&buf_cap, 0, sizeof(buf_cap));
    kr = cap_request(RESOURCE_DMA_BUFFER, region_id,
                     CAP_OP_DMA_DEVICE_READ | CAP_OP_DMA_DEVICE_WRITE, 0,
                     &buf_cap);
    if (kr == KERN_SUCCESS)
        kr = ct_register_dma(handle, &buf_cap);
    if (kr != KERN_SUCCESS)
        printf("cap_test: [14] WRONG — %s: the buffer was not handed over "
               "(kr=%d)\n", tname, (int)kr);
    else {
        memset((void *)uva, 0, 4096);
        kr = device_read_phys(handle, D_READ, block, 4096, pa_list, pa_cnt,
                              &got);
        if (kr != KERN_SUCCESS || got != 4096)
            printf("cap_test: [14] WRONG — %s could not read block %u, so "
                   "nothing was written (kr=%d, %u bytes)\n", tname,
                   (unsigned)block, (int)kr, (unsigned)got);
        else {
            memcpy(saved, (const void *)uva, 4096);
            for (i = 0; i < 4096; i++)
                ((unsigned char *)uva)[i] = (unsigned char)(i * 7u + 0x5Au);
            wkr = device_write_phys(handle, D_WRITE, block, 4096, pa_list,
                                    pa_cnt, &wrote);

            memset((void *)uva, 0, 4096);
            kr = device_read_phys(handle, D_READ, block, 4096, pa_list,
                                  pa_cnt, &got);
            for (i = 0; i < 4096 && same; i++)
                if (((unsigned char *)uva)[i]
                    != (unsigned char)(i * 7u + 0x5Au))
                    same = 0;
            if (kr != KERN_SUCCESS)
                same = 0;

            /* Put back after any write asked for, and read again. */
            memcpy((void *)uva, saved, 4096);
            pkr = device_write_phys(handle, D_WRITE, block, 4096, pa_list,
                                    pa_cnt, &put);
            memset((void *)uva, 0, 4096);
            kr = device_read_phys(handle, D_READ, block, 4096, pa_list,
                                  pa_cnt, &got);
            if (pkr != KERN_SUCCESS || put != 4096)
                back = 0;
            else if (kr != KERN_SUCCESS
                     || memcmp((const void *)uva, saved, 4096) != 0)
                back = -1;

            if (wkr != KERN_SUCCESS || wrote != 4096)
                printf("cap_test: [14] WRONG — %s refused a covered "
                       "physical write of block %u (kr=%d, %u bytes)\n",
                       tname, (unsigned)block, (int)wkr, (unsigned)wrote);
            else if (!same)
                printf("cap_test: [14] WRONG — %s read back something else "
                       "after a physical write of block %u (kr=%d)\n",
                       tname, (unsigned)block, (int)kr);
            else
                ok = 1;
            /* Two failures, said apart: refused, or said done and not. */
            if (back == 0) {
                printf("cap_test: [14] WRONG — %s: putting block %u back "
                       "was refused or short (kr=%d, %u bytes), and it may "
                       "still hold the test pattern (#596)\n", tname,
                       (unsigned)block, (int)pkr, (unsigned)put);
                ok = 0;
            } else if (back < 0) {
                printf("cap_test: [14] WRONG — %s: block %u was put back "
                       "(%u bytes) and does not read as it did before the "
                       "test (kr=%d), so it may still hold the test pattern "
                       "(#596)\n", tname, (unsigned)block, (unsigned)put,
                       (int)kr);
                ok = 0;
            } else if (ok)
                printf("cap_test: [14] %s wrote block %u through physical "
                       "addresses, read the same bytes back, and put the "
                       "block back as it was — the write half's addresses "
                       "reach the disk (#596)\n", tname, (unsigned)block);
        }
    }
    (void)device_dma_free(device_port, DEVICE_DMA_NO_BDF, kva, 4096);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)pa_list,
                        pa_cnt * sizeof(vm_address_t));
    return ok;
}

/*
 * The write half on `tport': 1 passed, 0 WRONG, -1 not attempted (said).
 * Who holds the partition is asked again through this task's own handle, the
 * moment before writing: scratch_target() asked before the handle existed.
 */
static int
the_write_half(mach_port_t device_port, mach_port_t tport, const char *tname)
{
    struct uros_cap  tok;
    security_token_t null_sec = { { 0, 0 } };
    char             blob[CAP_TOKEN_MAX];
    mach_port_t      handle = MACH_PORT_NULL;
    unsigned         open = 0, writing = 0;
    recnum_t         block = 0;
    kern_return_t    kr;
    int              ok;

    kr = cap_request(RESOURCE_BLK_DEVICE, cap_name_hash(tname),
                     CAP_OP_BLK_READ | CAP_OP_BLK_WRITE, 0, &tok);
    if (kr != KERN_SUCCESS) {
        printf("cap_test: [14] WRONG — %s is registered and no block "
               "capability was given for it (kr=%d)\n", tname, (int)kr);
        return 0;
    }
    memcpy(blob, &tok, sizeof(tok));
    kr = device_open_cap(tport, MACH_PORT_NULL, D_READ | D_WRITE, null_sec,
                         (char *)tname, blob,
                         (mach_msg_type_number_t)sizeof(tok), &handle);
    if (kr != KERN_SUCCESS || handle == MACH_PORT_NULL) {
        printf("cap_test: [14] WRONG — %s is registered and refused the open "
               "(kr=%d)\n", tname, (int)kr);
        return 0;
    }

    if (!ct_holders(handle, &open, &writing)) {
        printf("cap_test: [14] %s: the block server would not say who holds "
               "it now — the write is not attempted (#596)\n", tname);
        ok = -1;
    } else if (open != 0) {
        printf("cap_test: [14] %s: %u other handle%s opened it since it was "
               "chosen — the write is not attempted (#596)\n", tname, open,
               open == 1 ? "" : "s");
        ok = -1;
    } else if (!ct_last_block(handle, &block)) {
        printf("cap_test: [14] WRONG — %s did not say its size, so it has no "
               "last page to write (#596)\n", tname);
        ok = 0;
    } else
        ok = ct14_write_and_put_back(device_port, handle, tname, block);

    (void)device_close(handle);
    (void)mach_port_deallocate(mach_task_self(), handle);
    return ok;
}

/* ---- asked by main() ---- */

/* In order of preference: the arms on one handle run on the first that is there. */
static const char * const candidates[] = { "virtio_blk0a", "ahci0a" };

/* [2] to [5] and [54]: a handle is opened with a capability, and lasts no longer. */
int
the_block_servers_handles(mach_port_t device_port)
{
    int pass = 1;

    /*
     * Test [2]: device_open_cap with a zero-filled token must return
     * KERN_NO_ACCESS from block_device_server.  Tries the virtio-blk and
     * AHCI first-partition names in turn; if neither is registered in the
     * name server the arm says NOT ASKED rather than failing the suite:
     * whether the board carries a disk is the harness's to say (#591).
     */
    /*
     * ── The subject is chosen, not raced for (#529) ───────────────────
     *
     * 🔴 THIS USED TO TAKE WHICHEVER NAME APPEARED FIRST, and that decided
     * what arm [12] was testing.  The block server publishes the partitions
     * of its controllers one after the other ('virtio_blk0a' and then 'ahci0a'
     * under run-x86_64.sh), so a lookup landing between the two saw only one
     * of them -- and the arm's verdict became a report of when it happened to
     * look.  Twelve boots in twenty failed that way at -smp 4, on this branch
     * and on the baseline alike.
     *
     * 🔑 So each candidate gets the WHOLE budget before the next is
     * considered.  The list is a preference, not a race, and virtio-blk is
     * first on purpose: the capability path had never been exercised on it --
     * virtio-blk carried no physical DMA entry points until this same issue
     * added them -- and under run-x86_64.sh it is also the boot disk, the
     * partition every server is loaded from.  Under run-qemu.sh it is the boot
     * disk only with --virtio-first, so whether the chosen partition is the
     * boot disk is asked of "disk0a" (#592).
     *
     * ⚠️ The total wait is unchanged.  One thousand passes each rather than
     * two thousand over both, so a machine with neither disk waits exactly as
     * long as it used to and a machine with the preferred one answers just as
     * fast.
     */
    mach_port_t part_port = MACH_PORT_NULL;
    const char *found_name = NULL;
    /* Poll patiently for a BDS partition: HAL replay + MBR parse runs
     * in parallel with ipc_bench holding the CPU for several seconds.
     * The generous bound keeps the test stable across boot reordering
     * without hanging forever when no disk is present. */
    for (unsigned i = 0;
         i < sizeof(candidates) / sizeof(candidates[0]) && found_name == NULL;
         i++) {
        for (int tries = 0; tries < 1000; tries++) {
            if (netname_look_up(name_server_port, "",
                                (char *)candidates[i], &part_port) == KERN_SUCCESS) {
                found_name = candidates[i];
                break;
            }
            thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 50);
        }
        if (found_name == NULL)
            printf("cap_test: '%s' never appeared in the name server; "
                   "trying the next candidate\n", candidates[i]);
    }

    if (found_name == NULL) {
        /* NOT ASKED, as [14] says of a missing partition below (#591). */
        printf("cap_test: [2] device_open_cap negative — NOT ASKED, no "
               "partition in the name server (#591)\n");
    } else {
        int boot = is_the_boot_disk(part_port);

        printf("cap_test: the disk arms run on '%s'%s, %s\n", found_name,
               found_name == candidates[0]
               ? "" : " (not the preferred 'virtio_blk0a')",
               boot > 0 ? "the boot disk (disk0a)"
               : boot == 0 ? "not the boot disk (disk0a is another partition)"
               : "and 'disk0a' is not registered, so whether it is the boot "
                 "disk is not known");
        char zero_tok[CAP_TOKEN_MAX];
        memset(zero_tok, 0, sizeof(zero_tok));

        security_token_t null_sec = { { 0, 0 } };
        mach_port_t dev = MACH_PORT_NULL;
        kern_return_t dkr = device_open_cap(part_port,
                                            MACH_PORT_NULL,
                                            D_READ | D_WRITE,
                                            null_sec,
                                            (char *)found_name,
                                            zero_tok,
                                            (mach_msg_type_number_t)
                                                sizeof(struct uros_cap),
                                            &dev);
        if (dkr == KERN_NO_ACCESS) {
            printf("cap_test: [2] device_open_cap(%s) zero-token "
                   "rejected: OK\n", found_name);
        } else {
            printf("cap_test: [2] device_open_cap(%s) zero-token FAIL — "
                   "expected KERN_NO_ACCESS (%d), got %d\n",
                   found_name, KERN_NO_ACCESS, (int)dkr);
            pass = 0;
        }
    }

    /*
     * Test [3]: positive device_open_cap, then explicit device_close
     * (Issue #182).  The release is to be done as the close is answered,
     * and not left to the no-senders notification: this arm judges the
     * close's answer, and [4] the release (#1123).  It re-issues
     * device_close on the same name, whose receive right must have gone,
     * so that the second is a send error and not a second release: the
     * protocol-level "second close is harmless" guarantee.
     */
    if (found_name != NULL) {
        struct uros_cap tok;
        kern_return_t ckr = cap_request(RESOURCE_BLK_DEVICE,
                                        cap_name_hash(found_name),
                                        CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
                                        0,
                                        &tok);
        if (ckr != KERN_SUCCESS) {
            printf("cap_test: [3] WRONG — cap_request(%s) refused (kr=%d) on "
                   "a registered partition (#591)\n", found_name, ckr);
            pass = 0;
        } else {
            char ok_blob[CAP_TOKEN_MAX];
            memcpy(ok_blob, &tok, sizeof(tok));
            security_token_t null_sec = { { 0, 0 } };
            mach_port_t handle = MACH_PORT_NULL;
            kern_return_t okr = device_open_cap(part_port,
                                                MACH_PORT_NULL,
                                                D_READ | D_WRITE,
                                                null_sec,
                                                (char *)found_name,
                                                ok_blob,
                                                (mach_msg_type_number_t)sizeof(tok),
                                                &handle);
            if (okr == KERN_SUCCESS && handle != MACH_PORT_NULL) {
                printf("cap_test: [3] positive open ok, handle=0x%x — "
                       "calling device_close\n",
                       (unsigned)handle);

                if (!a_disk_reads_into_a_foreign_page(device_port, handle,
                                                      found_name))
                    pass = 0;

                kern_return_t ckr2 = device_close(handle);
                if (ckr2 == KERN_SUCCESS) {
                    printf("cap_test: [3] device_close ok — [4] asks whether "
                           "the handle's port went with it\n");
                } else {
                    printf("cap_test: [3] device_close FAIL — kr=%d\n",
                           (int)ckr2);
                    pass = 0;
                }

                /*
                 * Test [4]: a second close on the same name cannot release
                 * the handle again (#1104).  The block server's release,
                 * blk_handle_destroy(), destroys the handle's port before
                 * the first close is answered, so this one finds a dead
                 * name: MACH_SEND_INVALID_DEST, and ds_device_close() is
                 * never entered.  That answer is the release seen from
                 * here -- the port went with the first close, once -- and
                 * any other, KERN_SUCCESS above all, is a port that
                 * outlived it, through which the server can release the
                 * handle a second time.  The line used to print the
                 * answer and judge nothing, "must NOT trigger a second
                 * server-side release" in its own words; in 10026 lines of
                 * victus's logs it was MACH_SEND_INVALID_DEST every time.
                 */
                kern_return_t ckr3 = device_close(handle);
                if (ckr3 == MACH_SEND_INVALID_DEST) {
                    printf("cap_test: [4] a second device_close on the "
                           "closed handle: MACH_SEND_INVALID_DEST -- its port "
                           "went with the first close, which released it "
                           "once, and nothing is left to release again "
                           "(#1104)\n");
                } else {
                    printf("cap_test: [4] WRONG — a second device_close on "
                           "the closed handle answered %d (0x%x), not "
                           "MACH_SEND_INVALID_DEST: its port outlived the "
                           "first close, so the block server can release "
                           "the handle again (#1104)\n",
                           (int)ckr3, (unsigned)ckr3);
                    pass = 0;
                }

                (void)mach_port_deallocate(mach_task_self(), handle);
            } else {
                printf("cap_test: [3] positive open FAIL — kr=%d\n",
                       (int)okr);
                pass = 0;
            }
        }
    }

    /*
     * Test [5]: per-handle revocation (Issue #183).  Open a fresh
     * handle on the same partition with a NEW cap_id, do a small read
     * (must succeed), call cap_revoke on that cap_id, then issue
     * another read (must fail with KERN_NO_ACCESS because BDS marked
     * the handle as revoked from the cap_revoke_notify back-channel).
     *
     * BDS is single-threaded: by the time cap_revoke returns, the
     * notify message is already in BDS's port set; the next read on
     * the same handle is processed *after* the notify in FIFO order,
     * so the revoked flag is observed without any sleep.
     */
    if (found_name != NULL) {
        struct uros_cap tok5;
        kern_return_t ck5 = cap_request(RESOURCE_BLK_DEVICE,
                                        cap_name_hash(found_name),
                                        CAP_OP_BLK_READ | CAP_OP_BLK_WRITE,
                                        0,
                                        &tok5);
        if (ck5 != KERN_SUCCESS) {
            printf("cap_test: [5] WRONG — cap_request(%s) refused (kr=%d) on "
                   "a registered partition (#591)\n", found_name, (int)ck5);
            pass = 0;
        } else {
            char blob5[CAP_TOKEN_MAX];
            memcpy(blob5, &tok5, sizeof(tok5));
            security_token_t null_sec = { { 0, 0 } };
            mach_port_t h5 = MACH_PORT_NULL;
            kern_return_t okr5 = device_open_cap(part_port,
                                                 MACH_PORT_NULL,
                                                 D_READ | D_WRITE,
                                                 null_sec,
                                                 (char *)found_name,
                                                 blob5,
                                                 (mach_msg_type_number_t)sizeof(tok5),
                                                 &h5);
            if (okr5 != KERN_SUCCESS || h5 == MACH_PORT_NULL) {
                printf("cap_test: [5] open FAIL kr=%d\n", (int)okr5);
                pass = 0;
            } else {
                /* Pre-revoke: small read must succeed. */
                io_buf_ptr_t  buf = NULL;
                mach_msg_type_number_t got = 0;
                kern_return_t rkr1 = device_read(h5, 0, 0, 512,
                                                 &buf, &got);
                if (rkr1 == KERN_SUCCESS) {
                    printf("cap_test: [5] pre-revoke read ok (%u bytes)\n",
                           (unsigned)got);
                    if (buf && got > 0)
                        (void)vm_deallocate(mach_task_self(),
                                            (vm_offset_t)buf, got);
                } else {
                    printf("cap_test: [5] pre-revoke read FAIL kr=%d\n",
                           (int)rkr1);
                    pass = 0;
                }

                /* Revoke the cap.  BDS receives cap_revoke_notify
                 * synchronously via its main port set. */
                kern_return_t rvk = cap_revoke(tok5.cap_id);
                /* Note: sa_mach printf doesn't grok %llu; print kr on
                 * its own line so the int doesn't slip on the va_list. */
                printf("cap_test: [5] cap_revoke kr=%d\n", (int)rvk);
                if (rvk != KERN_SUCCESS) {
                    printf("cap_test: [5] cap_revoke FAIL\n");
                    pass = 0;
                }

                /* Post-revoke: same handle must reject I/O. */
                io_buf_ptr_t  buf2 = NULL;
                mach_msg_type_number_t got2 = 0;
                kern_return_t rkr2 = device_read(h5, 0, 0, 512,
                                                 &buf2, &got2);
                if (rkr2 == KERN_NO_ACCESS) {
                    printf("cap_test: [5] post-revoke read rejected: OK\n");
                } else {
                    printf("cap_test: [5] post-revoke read FAIL — "
                           "expected KERN_NO_ACCESS (%d), got %d (%u bytes)\n",
                           KERN_NO_ACCESS, (int)rkr2, (unsigned)got2);
                    if (buf2 && got2 > 0)
                        (void)vm_deallocate(mach_task_self(),
                                            (vm_offset_t)buf2, got2);
                    pass = 0;
                }

                (void)device_close(h5);
                (void)mach_port_deallocate(mach_task_self(), h5);
            }
        }
    }

    /* #747: and a handle ends with its capability's deadline. */
    if (found_name == NULL)
        printf("cap_test: [54] NOT ASKED — no partition in the name server "
               "(#747)\n");
    else if (!a_handle_ends_with_its_deadline(part_port, found_name))
        pass = 0;

    return pass;
}

/* And what it does with memory that is not its own, on every candidate. */
int
the_block_servers_dma(mach_port_t device_port)
{
    int pass = 1;

    /*
     * #532 runs last and on every candidate.  By this point the name server
     * has had the whole test's worth of time, so a partition that is absent
     * here is absent, not late -- and a short budget is enough to say so.
     */
    int b2_done = 0;		/* #599: the handle arms run once */
    int released_asked = 0;	/* #713: [65] runs once */
    for (unsigned i = 0;
         i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        mach_port_t p = MACH_PORT_NULL;

        if (netname_look_up(name_server_port, "", (char *)candidates[i], &p)
            != KERN_SUCCESS) {
            /*
             * 🔑 NOT ASKED, the third word, and not WRONG (#591).  This
             * binary cannot tell a board without the controller from one
             * that lost it -- i386's default board has no virtio-blk, so
             * there this line is printed for virtio_blk0a on every boot.
             * Whether the controller should be here is the harness's
             * question: it knows what it put on the board, and fails a
             * boot whose controller never attached (disks-attached.sh).
             * Said in the words the harnesses count, where it had read as
             * neither a failure nor a question set aside.
             */
            printf("cap_test: [14] '%s' NOT ASKED — not registered, so the "
                   "arm cannot run on that controller (#591)\n",
                   candidates[i]);
            continue;
        }
        if (!the_bytes_must_fit_the_pages(device_port, p, candidates[i]))
            pass = 0;
        /*
         * The writes go where nobody else holds the partition (#596): the
         * candidate, else its disk's partition c, else nowhere, said.  It
         * used to be "not the boot disk" (#592), and ext_server mounts
         * ahci0a as / by that name, so where ahci0a is not disk0a --
         * run-x86_64.sh, run-qemu.sh --virtio-first -- they landed in a
         * mounted filesystem.
         */
        {
            mach_port_t tport = MACH_PORT_NULL;
            char        tname[32] = "";

            if (scratch_target(p, candidates[i], &tport, tname,
                               sizeof(tname))
                && the_write_half(device_port, tport, tname) == 0)
                pass = 0;
            if (!a_handle_moves_data_only_its_way(device_port, p,
                                                  candidates[i], tport,
                                                  tname))
                pass = 0;		/* #614 */
            if (tport != MACH_PORT_NULL &&
                !a_handle_stays_inside_its_partition(device_port, tport,
                                                     tname))
                pass = 0;		/* #711 */
            /* #713: once, where the count of holders is this task's alone. */
            if (tport != MACH_PORT_NULL && !released_asked) {
                released_asked = 1;
                if (!a_handle_is_released_when_its_last_holder_dies(tport,
                                                                    tname))
                    pass = 0;
            }
            if (tport != MACH_PORT_NULL && tport != p)
                (void)mach_port_deallocate(mach_task_self(), tport);
        }
        if (!pages_lent_to_the_disk_come_back(device_port, p, candidates[i]))
            pass = 0;			/* #1196 */
        /* #537 step 3: on the controller behind the IOMMU, whichever is first. */
        if (strcmp(candidates[i], "ahci0a") == 0 &&
            !a_revoked_translation_is_refused(device_port, p, candidates[i]))
            pass = 0;
        /* #599: once, on the first candidate that is there. */
        if (!b2_done) {
            if (!a_page_nobody_granted_is_refused(device_port, p,
                                                  candidates[i]))
                pass = 0;
            if (!a_capability_is_its_handles(device_port, p, candidates[i]))
                pass = 0;
            if (!revoking_a_capability_takes_the_mapping_down(device_port, p,
                                                              candidates[i]))
                pass = 0;
            if (!a_handle_refuses_rather_than_evicts(device_port, p,
                                                     candidates[i]))
                pass = 0;
            if (!a_buffer_capability_is_a_buffers(device_port, p,
                                                  candidates[i]))
                pass = 0;
            if (!many_pages_in_one_request(device_port, p, candidates[i]))
                pass = 0;		/* #537 */
            b2_done = 1;
        }
        (void)mach_port_deallocate(mach_task_self(), p);
    }
    if (!released_asked)
        printf("cap_test: [65] NOT ASKED — no partition nobody else holds, "
               "where the count of a handle's holders is this task's (#713)\n");

    return pass;
}
