/*
 * Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 */

/*
 * exec_load.c — exec_server v0.1.0 core: read a static ELF binary
 * via libvfs, parse it via libelf, create a fresh task, lay out
 * its segments, build the initial stack, start the entry thread.
 *
 * Original Uros code, see feedback-study-never-copy.  No derivation
 * from Linux do_execve / FreeBSD do_execve / etc. — flow is dictated
 * by the System V ABI for argv/envp/auxv on the i386 stack and by
 * the OSF Mach task/thread API.
 */

#include "exec_types.h"
#include "exec_internal.h"

#include <libcap.h>             /* cap_provision (#235) */
#include <libelf.h>
#include <libvfs.h>
#include <mach/elf.h>           /* PT_LOAD, PF_*, ET_EXEC */
#include <mach.h>
#include <mach/cap_manifest.h>  /* TLV format (#235) */
#include <mach/mach_traps.h>
#include <mach/mach_interface.h>
#include <mach/task_special_ports.h>  /* TASK_CAP_PORT (#235) */
/*
 * 🔴 THIS MACHINE'S HEADER, NOT i386's BY NAME (#552).
 *
 * It was <mach/i386/thread_status.h>, which on an x86-64 compile redefines
 * MACHINE_THREAD_STATE_COUNT to i386_SAVED_STATE_COUNT over the correct value
 * -- and that count is what thread_get_state sizes its buffer from, so the
 * wrong machine's number wins silently.  Three files in ipc_bench had the same
 * line and the same consequence.
 *
 * ⚠️ And the sequence below is now the SEVENTH copy of "give a fresh thread a
 * program counter and a stack" in this tree: six were in ipc_bench (one helper
 * now), bootstrap has one per target in i386/set_regs.c and x86_64/set_regs.c,
 * and this is the third shape.  bootstrap's per-target FILES are this project's
 * established pattern for it; whoever ports exec_server to x86-64 should follow
 * that rather than grow this conditional.
 */
#include <mach/machine/thread_status.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ */
/*  File slurp via libvfs                                              */
/* ------------------------------------------------------------------ */

/*
 * Read the whole binary into a freshly malloc'd buffer.  Returns 0 on
 * success or one of EXEC_ERR_*.  Caller frees *out on success.
 */
static int
slurp_binary(const char *path, void **out, vm_size_t *out_size)
{
    vfs_fd_t fd;
    vfs_stat_t st;
    void *buf;
    ssize_t got;
    vm_size_t total = 0;

    *out = NULL;
    *out_size = 0;

    fd = vfs_open(path, VFS_O_RDONLY, 0);
    if (fd == VFS_FD_INVALID)
        return EXEC_ERR_NOT_FOUND;

    if (vfs_fstat(fd, &st) != 0) {
        vfs_close(fd);
        return EXEC_ERR_READ;
    }

    if (st.st_size == 0 || st.st_size > 16 * 1024 * 1024) {
        /* v0.1.0: refuse empty or insanely-large images.  Bumps with
         * mmap-backed loading once #228 v0.5.0+ lands. */
        vfs_close(fd);
        return EXEC_ERR_TOO_BIG;
    }

    buf = malloc((size_t)st.st_size);
    if (!buf) {
        vfs_close(fd);
        return EXEC_ERR_VM_SETUP;
    }

    /* Loop in case the fs_server returns a short read (libvfs leaves
     * the per-fd offset pointing at the next byte for us). */
    while (total < st.st_size) {
        got = vfs_read(fd, (char *)buf + total,
                       (size_t)(st.st_size - total));
        if (got < 0) {
            free(buf);
            vfs_close(fd);
            return EXEC_ERR_READ;
        }
        if (got == 0)
            break;     /* EOF before declared size — accept it */
        total += (vm_size_t)got;
    }

    vfs_close(fd);
    *out = buf;
    *out_size = total;
    return EXEC_OK;
}

/*
 * Whether `img' is a program for the machine this server runs on (#963): the
 * class and the machine <mach/elf.h> names as this one's.
 *
 * 🔴 libelf answers a different question.  It reads both classes, each with
 * its own machine, because it is a reader, and libelf.h says that a loader
 * has to ask for itself whether it can RUN what was read.  This one did not:
 * an i386 image was mapped, and its first thread started on its entry as
 * x86-64 code.
 */
static int
image_is_this_machine(const elf_image_t *img)
{
    return elf_machine(img) == ELF_TARGET_MACHINE &&
           elf_is_64bit(img) == (ELF_TARGET_CLASS == ELFCLASS64);
}

/* ------------------------------------------------------------------ */
/*  Relocation of a position-independent image                         */
/* ------------------------------------------------------------------ */

/*
 * A refusal of relocate_pie(), said once with the program's name.
 */
static int
pie_refused(const char *path, const char *why)
{
    printf("exec: %s is position-independent and names no dynamic linker, "
           "and is not relocated: %s (#963)\n", path, why);
    return EXEC_ERR_PARSE;
}

#if ELF_RELA_HAS_ADDEND

/* The gABI's packed relative relocations, which <mach/elf.h> does not name;
 * the number is the one in musl's <elf.h>.  A program linked with
 * -z pack-relative-relocs has them, and no RELA table to say so. */
#ifndef DT_RELR
#define DT_RELR		36
#endif

/*
 * Where in the file the `len' bytes the image addresses at `va' are, when all
 * of them are in the part of one PT_LOAD that the file holds.  NULL otherwise:
 * in no segment, across two, or in a segment's zero-filled tail.
 */
static unsigned char *
file_bytes_at(void *file_buf, const elf_image_t *img, uint64_t va,
              uint64_t len)
{
    int n = elf_phdr_count(img);
    int i;

    for (i = 0; i < n; i++) {
        elf_phdr_view_t ph;
        uint64_t into;

        if (elf_phdr_get(img, i, &ph) != ELF_OK)
            continue;
        /* data is NULL when the segment's file range is not all in the file */
        if (ph.type != PT_LOAD || ph.data == NULL || va < ph.vaddr)
            continue;
        into = va - ph.vaddr;
        if (into > ph.filesz || ph.filesz - into < len)
            continue;
        return (unsigned char *)file_buf + ph.offset + into;
    }
    return NULL;
}

/*
 * Relocate a position-independent image that names no dynamic linker (#963),
 * as bootstrap relocates the ones it loads (load.c).
 *
 * 🔴 NOBODY ELSE WILL.  exec_server left such an image as it was -- "for
 * dynamic images that is the interpreter's job" -- and an image that names no
 * interpreter has nobody to do it.  It ran at EXEC_DYN_BASE with every
 * address in its data still the linker's, which start at zero, and nothing
 * said so.  The first to need one is chora, whose modules resolve their
 * symbols against the program, so the program is a PIE that exports them.
 *
 * x86-64's relocations are RELA, and a static PIE has only R_X86_64_RELATIVE:
 * its slot is written `bias + addend', and what the slot held is not read.
 * So the result is the same if the image relocates itself afterwards, as
 * musl's start for a static PIE does.
 *
 * The slots are written in the file's bytes, before install_segments() copies
 * them into the task, so every slot has to be in the part of a PT_LOAD that
 * the file holds.  Refused, each with a line: a slot anywhere else, a table
 * that is not where it says, any other type of relocation, a library or a
 * PLT table to resolve -- that is a dynamic linker's job -- and a PIE with no
 * table at all, because a loader that finds no table and goes on is exactly
 * the silent success this replaces.
 */
static int
relocate_pie(void *file_buf, const elf_image_t *img, vm_address_t bias,
             const char *path)
{
    const Elf_Dyn *dyn = NULL;
    uint64_t       ndyn = 0, i;
    uint64_t       rela_va = 0, rela_size = 0;
    uint64_t       rela_ent = sizeof(Elf_Reloc);
    uint64_t       applied = 0;
    int            have_rela = 0;
    const unsigned char *table;
    int            k, nph = elf_phdr_count(img);

    for (k = 0; k < nph; k++) {
        elf_phdr_view_t ph;

        if (elf_phdr_get(img, k, &ph) != ELF_OK || ph.type != PT_DYNAMIC)
            continue;
        if (ph.data == NULL)
            return pie_refused(path, "its PT_DYNAMIC is not in the file");
        dyn  = (const Elf_Dyn *)ph.data;
        ndyn = ph.filesz / sizeof(Elf_Dyn);
        break;
    }
    if (dyn == NULL)
        return pie_refused(path, "it has no PT_DYNAMIC, and nothing says "
                           "where its relocations are");

    for (i = 0; i < ndyn && dyn[i].d_tag != DT_NULL; i++) {
        switch (dyn[i].d_tag) {
        case DT_RELA:
            rela_va = dyn[i].d_un.d_ptr;
            have_rela = 1;
            break;
        case DT_RELASZ:
            rela_size = dyn[i].d_un.d_val;
            break;
        case DT_RELAENT:
            rela_ent = dyn[i].d_un.d_val;
            break;
        case DT_NEEDED:
            return pie_refused(path, "it needs a library, which only a "
                               "dynamic linker loads");
        case DT_PLTRELSZ:
            if (dyn[i].d_un.d_val != 0)
                return pie_refused(path, "it has PLT relocations, whose "
                                   "symbols only a dynamic linker resolves");
            break;
        case DT_REL:
        case DT_RELSZ:
            return pie_refused(path, "it has a REL table, and this machine's "
                               "relocations are RELA");
        case DT_RELR:
            return pie_refused(path, "it has packed relative relocations "
                               "(DT_RELR), which this server does not apply");
        default:
            break;
        }
    }

    if (!have_rela || rela_size == 0)
        return pie_refused(path, "it has no RELA table, so nothing would be "
                           "relocated and it would run with the linker's "
                           "addresses");
    if (rela_ent != sizeof(Elf_Reloc) || rela_size % sizeof(Elf_Reloc) != 0)
        return pie_refused(path, "its RELA entries are not the size this "
                           "machine's are");
    table = file_bytes_at(file_buf, img, rela_va, rela_size);
    if (table == NULL)
        return pie_refused(path, "its RELA table is not in the file's part "
                           "of a segment");

    for (i = 0; i < rela_size / sizeof(Elf_Reloc); i++) {
        Elf_Reloc      r;
        unsigned char *slot;
        uint64_t       type;
        Elf_Addr       value;

        memcpy(&r, table + i * sizeof r, sizeof r);
        type = ELF_R_TYPE(r.r_info);
        if (type == ELF_R_NONE)
            continue;
        if (type != ELF_R_RELATIVE) {
            printf("exec: %s: relocation %lu at 0x%lx is of type %lu\n",
                   path, (unsigned long)i, (unsigned long)r.r_offset,
                   (unsigned long)type);
            return pie_refused(path, "a relocation other than RELATIVE "
                               "needs a symbol");
        }
        slot = file_bytes_at(file_buf, img, r.r_offset, sizeof(Elf_Addr));
        if (slot == NULL) {
            printf("exec: %s: relocation %lu writes at 0x%lx\n", path,
                   (unsigned long)i, (unsigned long)r.r_offset);
            return pie_refused(path, "a relocation writes outside the file's "
                               "part of a segment");
        }
        value = (Elf_Addr)(bias + (Elf_Addr)r.r_addend);
        memcpy(slot, &value, sizeof value);
        applied++;
    }

    printf("exec: %s -> %lu relocations applied for its base 0x%lx (#963)\n",
           path, (unsigned long)applied, (unsigned long)bias);
    return EXEC_OK;
}

#else	/* a REL machine */

/*
 * ⚠️ i386 keeps a relocation's addend in its slot, and applying one is
 * `*slot += bias' -- a different loop, which nothing there has needed: its
 * position-independent programs name a dynamic linker, and no test would run
 * the loop.  So such an image that names none is refused there, saying why,
 * where it used to run with the linker's addresses.
 */
static int
relocate_pie(void *file_buf, const elf_image_t *img, vm_address_t bias,
             const char *path)
{
    (void)file_buf;
    (void)img;
    (void)bias;
    return pie_refused(path, "this machine's relocations are REL, which "
                       "this server does not apply");
}

#endif	/* ELF_RELA_HAS_ADDEND */

/* ------------------------------------------------------------------ */
/*  A call on the new task that failed                                 */
/* ------------------------------------------------------------------ */

/* #1205: the caller, ended as it waited for its load, took its task along. */
static int
task_has_ended(mach_port_t task)
{
    mach_port_type_t type = 0;

    return mach_port_type(mach_task_self(), task, &type) == KERN_SUCCESS &&
           (type & MACH_PORT_TYPE_DEAD_NAME) != 0;
}

void
exec_task_refused(mach_port_t new_task, const char *fmt, ...)
{
    char    said[160];
    va_list ap;

    if (task_has_ended(new_task))       /* fail_after_task() says that */
        return;
    va_start(ap, fmt);
    (void)vsnprintf(said, sizeof said, fmt, ap);
    va_end(ap);
    printf("exec: %s\n", said);
}

/* ------------------------------------------------------------------ */
/*  Segment installation in the new task                               */
/* ------------------------------------------------------------------ */

/*
 * Load bias bases (#234).  ET_EXEC loads at bias 0 (its p_vaddr are
 * absolute).  A PT_INTERP dynamic linker is ET_DYN and gets relocated
 * to EXEC_INTERP_BASE; an ET_DYN/PIE main image (no fixed link address)
 * gets EXEC_DYN_BASE.  Both regions sit below the stack/vDSO window and
 * above the typical 0x08048000 ET_EXEC text, so they don't collide.
 */
#define EXEC_INTERP_BASE  0x40000000U
#define EXEC_DYN_BASE     0x56555000U

/*
 * For each PT_LOAD: vm_allocate at (vaddr + bias), vm_write the file
 * content, vm_protect to the segment's RWX flags.  `bias` is 0 for a
 * fixed-address ET_EXEC and the chosen load base for an ET_DYN image
 * (the interpreter, or a PIE main image).  The relocations of a PIE that
 * names no dynamic linker are already in the bytes (relocate_pie(), #963);
 * one that names a dynamic linker is relocated by it.
 */
static int
install_segments(mach_port_t new_task, const elf_image_t *img,
                 vm_address_t bias)
{
    int n = elf_phdr_count(img);
    int i;
    kern_return_t kr;

    for (i = 0; i < n; i++) {
        elf_phdr_view_t ph;
        vm_address_t addr;
        vm_address_t seg_va;
        vm_prot_t prot;

        if (elf_phdr_get(img, i, &ph) != ELF_OK)
            continue;
        if (ph.type != PT_LOAD || ph.memsz == 0)
            continue;

        seg_va = (vm_address_t)ph.vaddr + bias;

        /* Round to page boundaries for the kernel allocator. */
        addr = seg_va & ~(vm_address_t)0xFFFu;
        {
            vm_size_t size = (vm_size_t)((seg_va + ph.memsz + 0xFFFu)
                                         & ~(vm_address_t)0xFFFu) - addr;
            kr = vm_allocate(new_task, &addr, size, FALSE);
            if (kr != KERN_SUCCESS) {
                exec_task_refused(new_task,
                                  "vm_allocate(0x%x, 0x%x) failed kr=%d",
                                  (unsigned)addr, (unsigned)size, kr);
                return EXEC_ERR_VM_SETUP;
            }
        }

        /* Copy the file portion of the segment.  The tail
         * memsz - filesz is already zero from vm_allocate. */
        if (ph.filesz > 0 && ph.data) {
            kr = vm_write(new_task, seg_va,
                          (vm_offset_t)ph.data,
                          (mach_msg_type_number_t)ph.filesz);
            if (kr != KERN_SUCCESS) {
                exec_task_refused(new_task, "vm_write(0x%x, %u) failed kr=%d",
                                  (unsigned)seg_va, (unsigned)ph.filesz, kr);
                return EXEC_ERR_VM_SETUP;
            }
        }

        prot = VM_PROT_NONE;
        if (ph.flags & PF_R) prot |= VM_PROT_READ;
        if (ph.flags & PF_W) prot |= VM_PROT_WRITE;
        if (ph.flags & PF_X) prot |= VM_PROT_EXECUTE;

        kr = vm_protect(new_task, addr,
                        (vm_size_t)((seg_va + ph.memsz + 0xFFFu)
                                    & ~(vm_address_t)0xFFFu) - addr,
                        FALSE, prot);
        if (kr != KERN_SUCCESS) {
            exec_task_refused(new_task, "vm_protect(0x%x) failed kr=%d",
                              (unsigned)addr, kr);
            return EXEC_ERR_VM_SETUP;
        }
    }
    return EXEC_OK;
}

/*
 * Load a PT_INTERP dynamic linker (#234).  Reads the interpreter image
 * named by `interp_path`, parses it, and maps its PT_LOADs at
 * EXEC_INTERP_BASE.  On success *out_entry is the interpreter's runtime
 * entry point (base + e_entry), where control is handed off instead of
 * the application's e_entry.
 */
static int
load_interp(mach_port_t new_task, const char *interp_path,
            vm_address_t *out_base, uintptr_t *out_entry)
{
    void *ibuf = NULL;
    vm_size_t isz = 0;
    elf_image_t iimg;
    int rc;

    rc = slurp_binary(interp_path, &ibuf, &isz);
    if (rc != EXEC_OK) {
        printf("exec: cannot read interpreter \"%s\" rc=%d\n",
               interp_path, rc);
        return rc;
    }
    if (elf_open(ibuf, (size_t)isz, &iimg) != ELF_OK) {
        free(ibuf);
        return EXEC_ERR_PARSE;
    }
    if (!image_is_this_machine(&iimg)) {
        printf("exec: interpreter \"%s\" is an image of another machine "
               "(machine %u, %d-bit): this server runs %s images only\n",
               interp_path, (unsigned)elf_machine(&iimg),
               elf_is_64bit(&iimg) ? 64 : 32, ELF_TARGET_NAME);
        elf_close(&iimg);
        free(ibuf);
        return EXEC_ERR_PARSE;
    }
    /* The interpreter must itself be statically self-contained
     * (ET_DYN with no further PT_INTERP). */
    if (elf_type(&iimg) != ET_DYN || elf_interp(&iimg) != NULL) {
        elf_close(&iimg);
        free(ibuf);
        printf("exec: interpreter \"%s\" is not a bare ET_DYN\n",
               interp_path);
        return EXEC_ERR_PARSE;
    }

    rc = install_segments(new_task, &iimg, EXEC_INTERP_BASE);
    if (rc == EXEC_OK) {
        *out_base  = EXEC_INTERP_BASE;
        *out_entry = (uintptr_t)(EXEC_INTERP_BASE + elf_entry(&iimg));
    }

    elf_close(&iimg);
    free(ibuf);
    return rc;
}

/* ------------------------------------------------------------------ */
/*  Initial thread bring-up                                            */
/* ------------------------------------------------------------------ */

static int
start_thread(mach_port_t new_task, uintptr_t entry, vm_address_t stack_top,
             mach_port_t *out_thread)
{
    mach_port_t th;
#if defined(__x86_64__)
    struct x86_64_thread_state regs;
    unsigned int reg_count = x86_64_THREAD_STATE_COUNT;
#else
    struct i386_thread_state regs;
    unsigned int reg_count = i386_THREAD_STATE_COUNT;
#endif
    kern_return_t kr;

    kr = thread_create(new_task, &th);
    if (kr != KERN_SUCCESS) {
        exec_task_refused(new_task, "thread_create kr=%d", kr);
        return EXEC_ERR_THREAD_CREATE;
    }

    /* Pull the default state from the kernel so segment selectors
     * and the flags register are the right user-mode defaults; we only
     * override the program counter and the stack pointer.  A zeroed frame
     * would hand ring 3 a null code segment. */
#if defined(__x86_64__)
    kr = thread_get_state(th, x86_64_THREAD_STATE,
                          (thread_state_t)&regs, &reg_count);
#else
    kr = thread_get_state(th, i386_THREAD_STATE,
                          (thread_state_t)&regs, &reg_count);
#endif
    if (kr != KERN_SUCCESS) {
        exec_task_refused(new_task, "thread_get_state kr=%d", kr);
        return EXEC_ERR_THREAD_CREATE;
    }

#if defined(__x86_64__)
    regs.rip = (uint64_t)entry;
    /*
     * ⚠️ Exactly the top, and it said eight below it (#421).
     *
     * That was reasoning about a function, and _start is not one: the
     * System V ABI gives a process's entry point a stack pointer ON a
     * sixteen-byte boundary and AT argc, and every crt reads argc and its
     * frame through it.  exec_build_stack() answers that address.  Eight
     * below it put argc in a word that was not there, and the next word
     * where argv[0] should be.
     */
    regs.rsp = (uint64_t)stack_top;

    kr = thread_set_state(th, x86_64_THREAD_STATE,
                          (thread_state_t)&regs, reg_count);
#else
    regs.eip  = (unsigned int)entry;
    regs.uesp = (unsigned int)stack_top;

    kr = thread_set_state(th, i386_THREAD_STATE,
                          (thread_state_t)&regs, reg_count);
#endif
    if (kr != KERN_SUCCESS) {
        exec_task_refused(new_task, "thread_set_state kr=%d", kr);
        return EXEC_ERR_THREAD_CREATE;
    }

    /*
     * Leave the thread SUSPENDED (#262 step 3).  thread_create starts
     * it suspended; we no longer resume here.  The caller (libposix-uros
     * execve/spawn) hands over any inherited fds into the new task and
     * then issues thread_resume itself, so the new image's first user
     * instruction sees a fully populated fd table.
     */
    *out_thread = th;
    return EXEC_OK;
}

/* ------------------------------------------------------------------ */
/*  Top-level: orchestrate a full exec                                  */
/* ------------------------------------------------------------------ */

/*
 * A load that failed after it began on the task.  The task is the caller's
 * (#926): it is left as it is, half loaded, for the caller to terminate --
 * this server does not end a task it was only lent.
 */
static int
fail_after_task(mach_port_t new_task, const char *path, elf_image_t *img,
                int rc)
{
    if (task_has_ended(new_task))
        printf("exec: %s: the task that it was being loaded into has ended "
               "(#1205)\n", path);
    elf_close(img);
    return rc;
}

/* ------------------------------------------------------------------ */
/*  Manifest provisioning (#235)                                       */
/* ------------------------------------------------------------------ */

/*
 * Empty-default manifest used as fallback when the binary has no
 * embedded .uros_manifest section.  Hand-laid TLV blob — no need to
 * call mkmanifest at runtime.  Layout:
 *
 *   - 48-byte cap_manifest_header_t
 *   - 0 required entries
 *   - 0 delegatable entries
 *   - 12-byte name region "(noname)\0" padded to 4-byte align
 *
 * Total 64 bytes.  All offsets / counts validated by cap_server's
 * cap_manifest_validate so this must round-trip.
 */
#define DEFAULT_NAME      "(noname)"
#define DEFAULT_NAME_LEN  9            /* including the NUL */

static const struct {
    cap_manifest_header_t hdr;
    char                  name[12];    /* padded to multiple of 4 */
} default_manifest_blob = {
    .hdr = {
        .magic              = CAP_MANIFEST_MAGIC,
        .version            = CAP_MANIFEST_VERSION,
        .header_size        = (uint16_t)sizeof(cap_manifest_header_t),
        .total_size         = sizeof(cap_manifest_header_t) + 12u,
        .flags              = 0,
        .name_offset        = sizeof(cap_manifest_header_t),
        .name_length        = DEFAULT_NAME_LEN,
        .required_offset    = sizeof(cap_manifest_header_t),
        .required_count     = 0,
        .delegatable_offset = sizeof(cap_manifest_header_t),
        .delegatable_count  = 0,
        ._reserved          = { 0, 0 },
    },
    .name = DEFAULT_NAME,
};

/*
 * Look up the .uros_manifest ELF section.  When present, returns a
 * pointer + length into the file buffer (no copy).  When absent,
 * points to the static empty-default blob above.  Either way the
 * returned bytes live for the duration of exec_do_load.
 */
static void
extract_manifest(const elf_image_t *img,
                 const void **out_blob, uint32_t *out_len)
{
    elf_shdr_view_t sh;
    if (elf_shdr_find(img, ".uros_manifest", &sh) == ELF_OK &&
        sh.data != NULL &&
        sh.size >= sizeof(cap_manifest_header_t) &&
        sh.size <= CAP_MANIFEST_MAX_BYTES) {
        *out_blob = sh.data;
        *out_len  = (uint32_t)sh.size;
        return;
    }
    *out_blob = &default_manifest_blob;
    *out_len  = (uint32_t)sizeof(default_manifest_blob);
}

/*
 * Give `new_task' its per-task cap_port, derived from its caller's (#743):
 * what the manifest embedded in `img' asks for -- or the empty default --
 * cut to what the caller's manifest may hand on.  Best-effort: a task left
 * without a TASK_CAP_PORT is refused every capability it asks for (#511).
 * Returns 1 when the port is installed, 0 otherwise.
 *
 * 🔴 THE PROGRAM'S OWN FILE USED TO BE ITS POLICY.  This provisioned the
 * manifest in the binary as it stood, so whoever could write a binary that
 * something would exec wrote what it was allowed.  The file still says what
 * the program asks for; what it gets is the caller's to give.
 */
static int
derive_cap_port(mach_port_t new_task, const elf_image_t *img,
                const char *path, mach_port_t parent_caps,
                const void *manifest, uint32_t manifest_len)
{
    const void   *blob;
    uint32_t      blen;
    mach_port_t   cap_port = MACH_PORT_NULL;
    kern_return_t kr;

    /*
     * #964: a manifest the caller wrote, in place of the program's own --
     * the HAL's, which names the one function a driver is started for.  It
     * is cut to the caller's `delegatable' lines as the program's would be,
     * by cap_derive_child(): it asks, and grants nothing by itself.
     */
    if (manifest != NULL) {
        if (manifest_len < sizeof(cap_manifest_header_t) ||
            manifest_len > CAP_MANIFEST_MAX_BYTES) {
            printf("exec: %s -> no TASK_CAP_PORT: the manifest its caller "
                   "wrote is %u bytes, no manifest's size (#964)\n",
                   path ? path : "(?)", manifest_len);
            return 0;
        }
        blob = manifest;
        blen = manifest_len;
    } else
        extract_manifest(img, &blob, &blen);

    if (!MACH_PORT_VALID(parent_caps)) {
        printf("exec: %s -> no TASK_CAP_PORT: its caller has none to derive "
               "one from (#743)\n", path ? path : "(?)");
        return 0;
    }

    kr = cap_derive_child(parent_caps, new_task, blob, blen, &cap_port);
    /*
     * #937: nothing the program asks for is the caller's to hand on.  A port
     * would grant nothing, and cap_server gives none: the program runs with
     * no TASK_CAP_PORT, as one whose caller has none.
     */
    if (kr == CAP_ERR_NOTHING_TO_DERIVE) {
        printf("exec: %s -> no TASK_CAP_PORT: its caller has nothing it asks "
               "for to hand on (#937)\n", path ? path : "(?)");
        return 0;
    }
    if (kr != KERN_SUCCESS || cap_port == MACH_PORT_NULL) {
        exec_task_refused(new_task, "cap_derive_child(%s) failed kr=%d — it "
                          "runs without a TASK_CAP_PORT (#743)",
                          path ? path : "(?)", kr);
        return 0;
    }

    kr = task_set_special_port(new_task, TASK_CAP_PORT, cap_port);
    if (kr != KERN_SUCCESS) {
        exec_task_refused(new_task, "task_set_special_port(TASK_CAP_PORT) "
                          "failed kr=%d", kr);
        (void)mach_port_deallocate(mach_task_self(), cap_port);
        return 0;
    }

    printf("exec: %s -> TASK_CAP_PORT=0x%x, derived from its caller's "
           "(manifest %u bytes%s) (#743)\n",
           path ? path : "(?)", (unsigned)cap_port, blen,
           (blob == &default_manifest_blob) ? ", default" :
           (blob == manifest) ? ", its caller's" : "");

    /*
     * The task holds the port now; this copy would keep it from ever having
     * no senders, and cap_server from giving its slot back (#743).
     */
    (void)mach_port_deallocate(mach_task_self(), cap_port);
    return 1;
}

/*
 * #964: an image in `file_buf', loaded into `new_task' -- everything a load
 * does once the bytes are here, for exec_do_load(), which read them from a
 * file, and exec_do_load_image(), which was handed them.  The buffer is the
 * caller's, written in place by a PIE's relocation and freed by the caller.
 * `manifest', when not NULL, stands for the program's own (derive_cap_port()).
 * `reads_no_file' refuses an image that names a dynamic linker, which would be
 * read from a file: an image load must never wait for a filesystem.
 */
static int
load_image(mach_port_t new_task, mach_port_t parent_caps,
           void *file_buf, vm_size_t file_sz, const char *path,
           const void *manifest, uint32_t manifest_len, int reads_no_file,
           const void *argv_blob, mach_msg_type_number_t argv_len,
           const void *envp_blob, mach_msg_type_number_t envp_len,
           mach_port_t *out_thread)
{
    elf_image_t img;
    mach_port_t new_thread = MACH_PORT_NULL;
    vm_address_t stack_top;
    vm_address_t main_bias = 0;     /* ET_DYN load bias, 0 for ET_EXEC */
    vm_address_t interp_base = 0;   /* AT_BASE, 0 if no PT_INTERP */
    uintptr_t    start_entry;       /* where the first thread begins */
    const char  *interp;
    int rc;
    kern_return_t kr;

    *out_thread = MACH_PORT_NULL;

    /* 2. Parse with libelf. */
    if (elf_open(file_buf, (size_t)file_sz, &img) != ELF_OK)
        return EXEC_ERR_PARSE;
    /* v0.2.0 (#234): accept ET_EXEC (bias 0) and ET_DYN/PIE (loaded at
     * EXEC_DYN_BASE).  A PT_INTERP, if present, names a dynamic linker
     * we load below and hand control to instead of the app entry. */
    {
        uint32_t et = elf_type(&img);
        if (et != ET_EXEC && et != ET_DYN) {
            elf_close(&img);
            return EXEC_ERR_NOT_STATIC;
        }
    }
    if (reads_no_file && elf_interp(&img) != NULL) {
        printf("exec: %s names a dynamic linker, %s, which would be read "
               "from a file: an image load reads none (#964)\n", path,
               elf_interp(&img));
        elf_close(&img);
        return EXEC_ERR_NOT_STATIC;
    }
    if (!image_is_this_machine(&img)) {
        printf("exec: %s is an image of another machine (machine %u, "
               "%d-bit): this server runs %s images only\n", path,
               (unsigned)elf_machine(&img), elf_is_64bit(&img) ? 64 : 32,
               ELF_TARGET_NAME);
        elf_close(&img);
        return EXEC_ERR_PARSE;
    }

    /*
     * 3. The task is the caller's, made empty by the caller (#926): this
     *    server was handed it to load into, and is handed nothing else of
     *    the caller.  It used to be handed the caller's own task, to make
     *    this one with, and kept it.
     */

    /*
     * Page zero is nobody's (#421).  A task starts with an empty map, and an
     * allocation that may land anywhere lands at the bottom of it, so without
     * this the first one in an exec'd program was given address 0, and a NULL
     * pointer read that memory instead of faulting.  bootstrap does the same
     * for what it loads; a forked child inherits the entry.
     */
    {
        vm_address_t zero = 0;

        kr = vm_map(new_task, &zero, vm_page_size, 0, FALSE,
                    MEMORY_OBJECT_NULL, 0, TRUE,
                    VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY);
        if (kr != KERN_SUCCESS) {
            exec_task_refused(new_task, "reserving page zero kr=%d", kr);
            return fail_after_task(new_task, path, &img, EXEC_ERR_VM_SETUP);
        }
    }

    /* ET_DYN/PIE images load at a bias; fixed ET_EXEC at 0. */
    main_bias = (elf_type(&img) == ET_DYN) ? EXEC_DYN_BASE : 0;

    /*
     * 3.5. A position-independent image that names no dynamic linker is
     *      relocated here, in the file's bytes, before they are copied into
     *      the task (#963).  One that names a dynamic linker is left to it.
     */
    if (elf_type(&img) == ET_DYN && elf_interp(&img) == NULL) {
        rc = relocate_pie(file_buf, &img, main_bias, path);
        if (rc != EXEC_OK)
            return fail_after_task(new_task, path, &img, rc);
    }

    /* 4. Map every PT_LOAD into the child. */
    rc = install_segments(new_task, &img, main_bias);
    if (rc != EXEC_OK)
        return fail_after_task(new_task, path, &img, rc);

    /* 4.1. If the image names a dynamic linker (PT_INTERP), load it and
     *      hand control to its entry instead of the app's e_entry; the
     *      interpreter relocates the app and chains to AT_ENTRY (#234). */
    interp = elf_interp(&img);
    if (interp != NULL) {
        rc = load_interp(new_task, interp, &interp_base, &start_entry);
        if (rc != EXEC_OK)
            return fail_after_task(new_task, path, &img, rc);
    } else {
        start_entry = (uintptr_t)(elf_entry(&img) + main_bias);
    }

    /* 4.25. Derive the child's per-task cap_port from its caller's, by
     *       what the binary's .uros_manifest section asks for (#235,
     *       #743).  Done before vDSO + stack so libmach init reads
     *       TASK_CAP_PORT on the very first instruction.  Best-effort
     *       — see derive_cap_port. */
    (void)derive_cap_port(new_task, &img, path, parent_caps, manifest,
                          manifest_len);

    /* 4.5. Install the vDSO placeholder (v0.4.0 / #236).  Failure
     *      here is non-fatal — the binary can still run, libposix
     *      will just take the slow path on every syscall. */
    {
        vm_address_t vdso_base = 0;
        struct exec_auxv_hints hints;
        int vrc = exec_install_vdso(new_task, &vdso_base);
        if (vrc != EXEC_OK) {
            exec_task_refused(new_task, "vdso install failed rc=%d "
                              "(non-fatal)", vrc);
            vdso_base = 0;
        }

        memset(&hints, 0, sizeof(hints));
        /* AT_ENTRY is always the application's entry (with bias), even
         * when control first goes to the interpreter — the interpreter
         * reads AT_ENTRY to chain into the app after relocations. */
        hints.entry_va    = (vm_address_t)(elf_entry(&img) + main_bias);
        hints.vdso_base   = vdso_base;
        hints.interp_base = interp_base;   /* AT_BASE, 0 if static */

        /* AT_PHDR derivation (#248): the phdr table lives at file
         * offset e_phoff; for ET_EXEC the program headers are mapped
         * as part of whichever PT_LOAD whose file range covers that
         * offset.  Compute the runtime VA the same way Linux's
         * fs/binfmt_elf.c does, by scanning the PT_LOADs.  If no
         * segment claims the phdr range we just skip the hint —
         * static binaries without a self-referencing PT_LOAD don't
         * need AT_PHDR. */
        {
            uint64_t phoff = elf_phoff(&img);
            int n_ph = elf_phdr_count(&img);
            int i;
            for (i = 0; i < n_ph; i++) {
                elf_phdr_view_t ph;
                if (elf_phdr_get(&img, i, &ph) != ELF_OK)
                    continue;
                if (ph.type != PT_LOAD)
                    continue;
                if (phoff >= ph.offset &&
                    phoff <  ph.offset + ph.filesz) {
                    hints.phdr_va = (vm_address_t)
                        (ph.vaddr + (phoff - ph.offset) + main_bias);
                    hints.phent   = elf_phentsize(&img);
                    hints.phnum   = (uint32_t)n_ph;
                    break;
                }
            }
        }

        /* 5. Set up the initial stack with argv/envp/auxv. */
        rc = exec_build_stack(new_task, argv_blob, argv_len,
                              envp_blob, envp_len, &hints, &stack_top);
    }
    if (rc != EXEC_OK)
        return fail_after_task(new_task, path, &img, rc);

    /* 6. Bring up the entry thread — at the interpreter's entry when a
     *    PT_INTERP was present, otherwise at the app's (biased) entry. */
    rc = start_thread(new_task, start_entry, stack_top, &new_thread);
    if (rc != EXEC_OK)
        return fail_after_task(new_task, path, &img, rc);

    elf_close(&img);

    *out_thread = new_thread;
    return EXEC_OK;
}

int
exec_do_load(mach_port_t new_task, mach_port_t parent_caps,
             const char *path,
             const void *argv_blob, mach_msg_type_number_t argv_len,
             const void *envp_blob, mach_msg_type_number_t envp_len,
             mach_port_t *out_thread)
{
    void *file_buf = NULL;
    vm_size_t file_sz = 0;
    int rc;

    *out_thread = MACH_PORT_NULL;

    /* 1. Read the binary. */
    rc = slurp_binary(path, &file_buf, &file_sz);
    if (rc != EXEC_OK)
        return rc;
    rc = load_image(new_task, parent_caps, file_buf, file_sz, path, NULL, 0,
                    0, argv_blob, argv_len, envp_blob, envp_len, out_thread);
    free(file_buf);
    return rc;
}

/*
 * #964: an image the caller hands, loaded into a task the caller made -- a
 * driver, for the HAL, whose program comes from the boot bundle before any
 * disk is served.  The name in this server's lines is the image's argv[0].
 */
int
exec_do_load_image(mach_port_t new_task, mach_port_t parent_caps,
                   void *image, vm_size_t image_len,
                   const void *manifest, uint32_t manifest_len,
                   const void *argv_blob, mach_msg_type_number_t argv_len,
                   const void *envp_blob, mach_msg_type_number_t envp_len,
                   mach_port_t *out_thread)
{
    char name[64];
    size_t i;

    *out_thread = MACH_PORT_NULL;
    for (i = 0; i + 1 < sizeof name && i < argv_len &&
                ((const char *)argv_blob)[i] != '\0'; i++)
        name[i] = ((const char *)argv_blob)[i];
    name[i] = '\0';
    if (i == 0)
        strcpy(name, "(an image)");
    if (image == NULL || image_len == 0)
        return EXEC_ERR_PARSE;
    return load_image(new_task, parent_caps, image, image_len, name,
                      manifest, manifest_len, 1, argv_blob, argv_len,
                      envp_blob, envp_len, out_thread);
}
