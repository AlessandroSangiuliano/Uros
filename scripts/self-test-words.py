#!/usr/bin/env python3
# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# self-test-words.py -- a self-test's failure line says WRONG (#839).
#
# scripts/run-x86_64.sh fails a boot on a line that says WRONG or FAIL, an
# assertion or a panic, and on nothing else; the merge test judges every boot
# with it.  The kernel's self-tests said many of their failures in capitals of
# their own -- "NOT refused?!", "STILL MAPPED", "DISAGREES", "LEAKED" -- and 53
# of those lines in x86_64/boot/boot_c.c could stand in the log of a boot the
# harness called PASSED.  They say WRONG now, and this keeps it so.
#
# The user-space tests had words of their own too: for a question the machine
# could not pose, DID NOT RUN, NOT APPLICABLE, SKIPPED and NOT DECIDED, which
# run-x86_64.sh did not count as it counts NOT ASKED (#563); and for a failure,
# capitals beside the verdict -- 109 strings in uros/src/tests at ad4202b3.
# They say NOT ASKED or WRONG now, and their files are checked as well.
#
# The rule, for every string in the files it is given, read as the compiler
# reads it -- adjacent literals, across lines, are one string:
#
#   a string with "?!", or with a word in capitals that is not a name, says
#   WRONG, FAIL or NOT ASKED, or carries the mark  not judged here (#839)  in
#   a comment on one of its lines, or before it in its statement: a mark on a
#   line of its own, or inside a statement, covers every string after it to
#   the statement's end -- the next ';', '{' or '}'.
#
# A name is a register, a field, a feature, an instruction, a table, an
# acronym, an errno value or a verdict (PASS): the lists below, any word with a
# digit, an underscore or a dot in it (CR3, LAM_SUP, EFER.LMA), and a signal
# (SIGCHLD).  The mark is for a string that describes the machine -- a
# property the kernel handles, not a check of its own -- and for a fragment of
# a line whose verdict, WRONG when any part of the line failed, comes in a
# later string of the same line.
#
# A new self-test that says a failure in capitals of its own fails this check,
# with the line; so does a name this list does not know yet, which goes in the
# list.
#
# Usage: self-test-words.py [FILE...]   (default: the self-tests,
#        x86_64/boot/boot_c.c, every *_test.c and *_bench.c of the kernel,
#        and every C file of uros/src/tests)
# Exit:  0 when every string keeps the rule, 1 with each that does not, 2 when
#        a file cannot be read.

import glob
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# The kernel's self-tests: the boot's own, and every test and bench beside it;
# and the user-space tests, every file of them.
DEFAULT = ["uros/src/mach_kernel/x86_64/boot/boot_c.c",
           "uros/src/mach_kernel/**/*_test.c",
           "uros/src/mach_kernel/**/*_bench.c",
           "uros/src/tests/**/*.c"]

NAMES = set("""
ACPI AHCI AMD APIC AST ATA AVX BAR BIOS BSP CET CGA CPU CPUID CSTAR DMA DMAR
DSDT ECAM EFER EGA EIME EIP ELF EOI ESP ESR FADT FIFO FMASK FPU FRED FSB
FSGSBASE FXSAVE GDT GIB GRUB GSI HITM HLT HPET ICR IDT INTEL INVLPG INVPCID
IOAPIC IOMMU IOVA IPC IPI IRET IRETQ IRQ IRR ISA ISR IST IVRS KIB KVM LAPIC
LASS LDR LDT LLC LMA LME LPC LSTAR LVT MACH MADT MCE MCFG MIB MIG MMIO MSI
MSIX MSR MTRR MWAIT MXCSR NMI NONE NVME NXE OSF OSFXSR OSXMMEXCPT OSXSAVE PAE
PASS PASSED PAT PCE PCI PCID PCIDE PCIE PDE PDPT PGE PIC PIT PKE PKS PML PPR
PSE PTE PVI QEMU RAM RDTSC RDTSCP READ RFLAGS RIP ROM RPC RSDP RSDT RSP RTC
RWX SATA SCE SDM SMAP SMBIOS SMEP SMI SMM SMP SMXE SPLHI SSDT SSE STAR SVM SVR
SWAPGS SYSCALL SYSENTER SYSEXIT SYSRET TCG TIMESHARE TLB TMR TPR TSC TSD TSS
UART UEFI UINTR UMIP URMACH USB VGA VIRTIO VME VMX VMXE XAPIC XSAVE XSAVES
XSDT
""".split())

# The user-space tests' names: errno values, wait() flags, the servers and the
# pieces of ELF, POSIX and the processor their lines name, proc_server's PERM,
# a thread's state as the kernel reports it (WAITING), the signature CPUID
# gives under TCG, and the words of "ALL TESTS PASSED", the verdict
# run-x86_64.sh and the i386 suite wait for.  A signal is named by its form
# (SIGCHLD, SIGWINCH), not listed.
NAMES |= set("""
E2BIG EACCES EAGAIN EBADF EBUSY ECANCELED ECHILD ECONNREFUSED EDEADLK EDOM
EEXIST EFAULT EFBIG EINTR EINVAL EIO EISDIR ELOOP EMFILE EMLINK ENAMETOOLONG
ENFILE ENODEV ENOENT ENOEXEC ENOMEM ENOSPC ENOSYS ENOTDIR ENOTEMPTY ENOTSUP
ENOTTY ENXIO EOPNOTSUPP EOVERFLOW EPERM EPIPE ERANGE EROFS ESPIPE ESRCH
ETIMEDOUT EWOULDBLOCK EXDEV WCONTINUED WNOHANG WNOWAIT WUNTRACED
AUXV BDS CMOS CPL DEL ELCR FLIPC GOT HAL KAT NDR NUL NULL PIE PLT POSIX RELA
RELATIVE SHA SIMD VZEROALL XINUSE XMM ASCII LBA ERRORCHECK RECURSIVE WIRED
WRITE WAIT WAITV TIMEOFDAY THRI TEST TESTS ALL PERM WAITING TCGTCGTCGTCG
""".split())
SIGNAL = re.compile(r"^SIG[A-Z]{2,}$")

MARK = "not judged here (#839)"
WORD = re.compile(r"\b[A-Z][A-Za-z0-9_.']*[A-Z0-9_.]\b")
CAPS = re.compile(r"^[A-Z][A-Z']+$")


def strings(src):
    """Yield (first line, last line, text, marked) for each string the compiler
    sees.  `marked' says a mark came before it in its statement: a mark on a
    line of its own, or inside a statement, covers every string from where it
    stands to the statement's end -- a ';', '{' or '}' -- so that one mark
    covers a chain of fragments.  A mark after a statement's end, on that end's
    line, covers no statement after it, only the strings of its line, which
    check() looks for."""
    i, n, line = 0, len(src), 1
    cur = None			# [first line, last line, text, marked]
    marked = False
    begun = False		# code since the last ';', '{' or '}'
    while i < n:
        c = src[i]
        if c == "\n":
            line += 1
            i += 1
        elif src.startswith("/*", i) or src.startswith("//", i):
            if src[i + 1] == "*":
                j = src.find("*/", i + 2)
                j = n if j < 0 else j + 2
            else:
                j = src.find("\n", i)
                j = n if j < 0 else j
            if MARK in src[i:j] and (begun or not src[src.rfind("\n", 0, i) + 1:i].strip()):
                marked = True
            line += src.count("\n", i, j)
            i = j
        elif c == "'":
            begun = True
            j = i + 1
            while j < n and src[j] != "'":
                j += 2 if src[j] == "\\" else 1
            i = j + 1
        elif c == '"':
            begun = True
            j, text = i + 1, []
            while j < n and src[j] != '"':
                if src[j] == "\\":
                    text.append(src[j:j + 2])
                    j += 2
                else:
                    text.append(src[j])
                    j += 1
            if cur is not None:
                cur[1] = line
                cur[2] += "".join(text)
                cur[3] = cur[3] or marked
            else:
                cur = [line, line, "".join(text), marked]
            i = j + 1
        elif c in " \t\r":
            i += 1
        else:
            if cur is not None:
                yield tuple(cur)
                cur = None
            if c in ";{}":
                marked = False
                begun = False
            else:
                begun = True
            i += 1
    if cur is not None:
        yield tuple(cur)


def breaks(text):
    """The words of `text' that break the rule, or None when it keeps it."""
    if "WRONG" in text or "FAIL" in text or "NOT ASKED" in text:
        return None
    bad = ["?!"] if "?!" in text else []
    for w in WORD.findall(text):
        core = w.rstrip(".'")
        bare = core.replace("'", "")
        if CAPS.match(core) and len(core) >= 3 and bare not in NAMES and not SIGNAL.match(bare):
            bad.append(core)
    return bad or None


def check(path):
    try:
        src = open(path, encoding="utf-8", errors="replace").read()
    except OSError as e:
        print("self-test-words: cannot read %s: %s" % (path, e))
        return None
    lines = src.split("\n")
    found = []
    for first, last, text, marked in strings(src):
        bad = breaks(text)
        if bad is None or marked:
            continue
        if any(MARK in s for s in lines[first - 1:last]):
            continue
        found.append("%s:%d: %s -- %s" % (os.path.relpath(path, ROOT), first, " ".join(sorted(set(bad))),
                                          text.replace("\\r\\n", "")[:120]))
    return found


def main(argv):
    files = argv[1:] or sorted(set(p for f in DEFAULT
                                   for p in glob.glob(os.path.join(ROOT, f), recursive=True)))
    found, unread = [], 0
    for f in files:
        r = check(f)
        if r is None:
            unread += 1
        else:
            found += r
    for f in found:
        print(f)
    if unread:
        return 2
    if found:
        print("self-test-words: %d string(s) say a failure in words of their own, not WRONG (#839): say WRONG, "
              "or mark the line \"/* %s */\" if it is not a verdict, or add a name to the list"
              % (len(found), MARK))
        return 1
    print("self-test-words: every string in %d file(s) keeps the rule (#839)" % len(files))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
