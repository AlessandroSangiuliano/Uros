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
# So are the servers' (#1107), whose self-tests -- hello_server's smokes,
# the AHCI driver's IOMMU probes, pci_scan's check that a BAR took its
# address back, the block server's check that a revocation reached the
# kernel -- said SKIP, MISMATCH, STILL, SUCCEEDED and DID NOT TAKE among 97
# strings in capitals the rule had never read; most of the others were
# names, which the list now knows.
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
# And a test's summary, "N of M arms passed", says WRONG when N is not M
# (#1106).  run-x86_64.sh waits for that line as the program's end and does not
# compare N with M, so an arm that failed without a line of its own passed the
# boot.  Each test's count is of the arms it asked -- one set aside is counted
# as neither passed nor failed -- and the rule, for every summary of every
# statement, N and M each a number or any of printf's integer conversions
# (%d, %u, %ld, %zu ... and <inttypes.h>'s PRI macros, which are strings):
#
#   N and M written in the string: the same, or the string says WRONG;
#   N or M a conversion: the string says WRONG, or a "%s" after "arms passed"
#   and, in the same statement, a string that says WRONG --
#   `passed == arms ? "" : " -- WRONG"'.
#
# Its last line says how many summaries it read, so that whoever reads it can
# tell a rule kept from a rule with nothing left to read (#1106's review).
#
# And the rule's readings are its own to keep: run with no file named, as the
# merge test and ci/job.sh run it, it first asks itself FORMS below, each with
# the answer it must give.  A check that has lost a reading -- in a conflict
# resolved the wrong way, say -- answers one of them wrongly, and says it
# could not answer, status 2, instead of a 0 that its readers would take.
# No ablation can hold them all: a C file whose summary keeps the condition
# and loses its "%s" does not compile.
#
# Usage: self-test-words.py [FILE...]   (default: the self-tests,
#        x86_64/boot/boot_c.c, every *_test.c and *_bench.c of the kernel,
#        every C file of uros/src/tests and of uros/src/servers)
#        self-test-words.py --forms   (only its own forms)
# Exit:  0 when every string keeps both rules, 1 with each that does not, 2
#        when a file cannot be read or one of its own forms is answered
#        wrongly.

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
           "uros/src/tests/**/*.c",
           "uros/src/servers/**/*.c"]

NAMES = set("""
ACPI AHCI AMD APIC AST ATA AVX BAR BIOS BSP CAP CET CFIS CGA CPU CPUID CSTAR DMA DMAR
DRHD DSDT ECAM EFER EGA EIME EIP ELF EOI ESP ESR FADT FIFO FMASK FPU FRED FRO FSB
FSGSBASE FXSAVE GDT GIB GRUB GSI HITM HLT HPET ICR IDT INTEL INVLPG INVPCID
IOAPIC IOMMU IOTLB IOVA IPC IPI IRE IRET IRETQ IRO IRQ IRR ISA ISR IST IVHD IVMD IVRS KIB KVM
LAPIC LASS LDR LDT LLC LMA LME LPC LSTAR LVT MACH MADT MCE MCFG MIB MIG MMIO MSI
MSIX MSR MTRR MWAIT MXCSR NMI NONE NVME NXE OSF OSFXSR OSXMMEXCPT OSXSAVE PAE
PASS PASSED PAT PCE PCI PCID PCIDE PCIE PDE PDPT PGE PIC PIT PKE PKS PML PPR
PSE PTE PVI QEMU RAM RDTSC RDTSCP READ RFLAGS RIP RMRR ROM RPC RSDP RSDT RSP RTC
RWX SATA SCE SDM SMAP SMBIOS SMEP SMI SMM SMP SMXE SPLHI SSDT SSE STAR SVM SVR
SWAPGS SYSCALL SYSENTER SYSEXIT SYSRET TCG TIMESHARE TLB TMR TPR TSC TSD TSS
UART UEFI UID UINTR UMIP URMACH USB VGA VIRTIO VME VMX VMXE XAPIC XSAVE XSAVES
XSDT
""".split())

# The user-space tests' names: errno values, wait() flags, the servers and the
# pieces of ELF, POSIX and the processor their lines name, proc_server's PERM,
# a thread's state as the kernel reports it (WAITING), the signature CPUID
# gives under TCG, the environment's PATH that posix_spawnp() searches (#1165),
# and the words of "ALL TESTS PASSED", the verdict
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
PATH
""".split())
# The servers' names (#1107): AHCI's registers and fields and ATA's commands,
# the partition schemes, the ELF relocation kind, a module's ABI, a terminal,
# the UART's registers, the instructions that seed cap_server's key and the MAC
# it signs with, a NORMA kernel, the HAL's BOUND -- a device's state -- and
# DENY, the word cap_server logs a refusal with: the test that asked for what
# was refused is the one that judges it.  And a GPT's signature, EFI PART, and
# UROS, which the disks that a test makes have in their serial numbers (#967).
NAMES |= set("""
ABAR ATAPI CLB CMD FIS FRE GHC HBA IDENTIFY NCQ SACT SERR SSTS TFD GPT IDE MBR REL
ABI TTY IER LCR MCR THRE MAC RDRAND RDSEED NORMA BOUND DENY EFI PART UROS
""".split())
SIGNAL = re.compile(r"^SIG[A-Z]{2,}$")

MARK = "not judged here (#839)"
WORD = re.compile(r"\b[A-Z][A-Za-z0-9_.']*[A-Z0-9_.]\b")
CAPS = re.compile(r"^[A-Z][A-Z']+$")
# printf's integer conversions, all of them: a count kept in a size_t is
# printed with %zu, and -Werror with printf's format attribute sees to it.
CONV = r"%[-#0 +']*(?:\*|\d+)?(?:\.(?:\*|\d+))?(?:hh|h|ll|l|z|j|t|L|q)?[diouxX]"
# Between M and "arms passed", no other " of ": a "%zu of %zu rounds; 0 of 4
# arms passed" holds two counts, and only the second is the summary.
SUMMARY = re.compile(r"(" + CONV + r"|\d+) of (" + CONV + r"|\d+) (?:(?! of )[^\"])*?arms passed")
# <inttypes.h>'s conversions are macros that are strings: "%" PRIu32 " of " is
# one string to the compiler, so the macro is read as a conversion's letter.
PRI_MACRO = re.compile(r"PRI[A-Za-z0-9_]+")

# The summaries' rule as statements of C, with the answer each must give:
# True, named; False, left.  Each reading of the rule that a mutant of this
# file has been seen to lose is held by a form, and a reading lost is a form
# answered wrongly (#1106's review: the four mutants of its first targeted
# round -- the old %d/%u conversions, the first summary of a string alone, no
# PRI macros, no "%s" clause -- and the twelve of its second each kept every
# ablation and the line of success).
FORMS = [
    (r'printf("a: %d of %d arms passed\n", p, n);', True),
    (r'printf("a: %d of %d arms passed%s\n", p, n, p == n ? "" : " -- WRONG");', False),
    (r'fprintf(stderr, "a: %d of %d arms passed\n", p, n);', True),
    (r'printf("a: %ld of %ld arms passed\n", p, n);', True),
    (r'printf("a: %ld of %zu arms passed\n", p, z);', True),
    (r'printf("a: %i of %i arms passed\n", p, n);', True),
    (r'printf("a: %lu of %lu arms passed%s\n", p, z, p == z ? "" : " -- WRONG");', False),
    (r'printf("a: %" PRIu32 " of %" PRIu32 " arms passed\n", p, n);', True),
    (r'printf("a: %" PRIu32 " of %" PRIu32 " arms passed%s\n", p, n, p == n ? "" : " -- WRONG");', False),
    (r'printf("a: 3 of 4 arms passed\n");', True),
    (r'printf("a: 0 of 4 arms passed -- WRONG\n");', False),
    (r'printf("a: 4 of 4 arms passed\n");', False),
    (r'printf("a: 0 of 3 arms passed%s\n", p == n ? "" : " -- WRONG");', True),
    (r'printf("a: 0 of %d arms passed%s\n", n, n == 0 ? "" : " -- WRONG");', False),
    (r'printf("a: 0 of %d arms passed -- WRONG\n", n);', False),
    (r'printf("a: 0 of %d arms passed\n", n);', True),
    (r'printf("a: %d of %d arms passed%s\n", p, n, p == n ? "" : "");', True),
    (r'say("a: %d of %d arms passed\n", " -- WRONG", p, n);', True),
    (r'printf("a: 3 of 3 setup arms passed, %d of %d arms passed\n", p, n);', True),
    (r'printf("a: 3 of 3 setup arms passed, %d of %d arms passed%s\n", p, n, p == n ? "" : " -- WRONG");', False),
    (r'printf("a: %zu of %zu rounds; a: 0 of 4 arms passed%s\n", r, t, ok ? "" : " -- WRONG");', True),
    (r'printf("a: %ld of %ld rounds; a: 2 of 2 arms passed\n", r, t);', False),
    (r'printf("a: 4 of 4 lines written, %d of %d arms passed\n", p, n);', True),
    (r'printf("a: %d of %d round trips came back\n", p, n);', False),
    # #1106's second targeted review: twelve more mutants kept the forms above
    # -- every flag, width, precision, length and letter of a conversion, the
    # end of a statement at ';' and at '{', a summary that is not the first
    # string of its statement, a "%s" before "arms passed", N above M.
    (r'printf("a: %llu of %llu arms passed\n", p, n);', True),
    (r'printf("a: %hu of %hu arms passed\n", p, n);', True),
    (r'printf("a: %jd of %jd arms passed\n", p, n);', True),
    (r'printf("a: %2d of %2d arms passed\n", p, n);', True),
    (r'printf("a: %-3d of %-3d arms passed\n", p, n);', True),
    (r'printf("a: %.1d of %.1d arms passed\n", p, n);', True),
    (r'printf("a: %x of %x arms passed\n", p, n);', True),
    (r'if (bad) printf("a: [3] -- WRONG\n"); printf("a: %d of %d arms passed%s\n", p, n, p == n ? "" : "");', True),
    (r'if (strcmp(s, "a: [2] -- WRONG") == 0) { printf("a: %d of %d arms passed%s\n", p, n, p == n ? "" : ""); }', True),
    (r'say("a", "%d of %d arms passed\n", p, n);', True),
    (r'say("%s: %d of %d arms passed\n", " -- WRONG", s, p, n);', True),
    (r'printf("a: 5 of 4 arms passed\n");', True),
    # And through check_source(), as the files are read: a summary written
    # across two lines, two in one statement the first of which says WRONG, a
    # span as short as it can be, "of" inside a word of it, and a summary
    # under the words rule's mark, which #1106's rule does not take.
    (r'printf("a: %d of %d "' '\n' r'       "arms passed\n", p, n);', True),
    (r'say("a: 0 of %d arms passed -- WRONG\n", "b: %d of %d arms passed\n", n, p, n);', True),
    (r'printf("a: %d of %d arms passed%s, arms passed\n", p, n, p == n ? "" : " -- WRONG");', False),
    (r'printf("a: %d of %d offline arms passed\n", p, n);', True),
    ('/* ' + MARK + ' */\n' r'printf("a: %d of %d arms passed\n", p, n);', True),
]


def forms_answered_wrongly():
    """Of FORMS, those this check answers otherwise than it must."""
    wrong = []
    for text, named in FORMS:
        summaries = check_source("void f(void) {\n" + text + "\n}\n", "form")[1]
        if bool(summaries) != named:
            wrong.append((named, text))
    return wrong


def strings(src):
    """Yield (first line, last line, text, marked, statement) for each string
    the compiler sees.  `marked' says a mark came before it in its statement:
    a mark on a line of its own, or inside a statement, covers every string
    from where it stands to the statement's end -- a ';', '{' or '}' -- so
    that one mark covers a chain of fragments.  A mark after a statement's
    end, on that end's line, covers no statement after it, only the strings of
    its line, which check() looks for.  `statement' numbers the statements, so
    that the strings of one can be read together."""
    i, n, line = 0, len(src), 1
    cur = None			# [first line, last line, text, marked, statement]
    marked = False
    begun = False		# code since the last ';', '{' or '}'
    stmt = 0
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
                cur = [line, line, "".join(text), marked, stmt]
            i = j + 1
        elif c in " \t\r":
            i += 1
        elif cur is not None and PRI_MACRO.match(src, i) and not (src[i - 1].isalnum() or src[i - 1] == "_"):
            cur[2] += "d"
            i = PRI_MACRO.match(src, i).end()
        else:
            if cur is not None:
                yield tuple(cur)
                cur = None
            if c in ";{}":
                marked = False
                begun = False
                stmt += 1
            else:
                begun = True
            i += 1
    if cur is not None:
        yield tuple(cur)


def breaks(text):
    """The words of `text' that break the rule, or None when it keeps it.
    UNKNOWN is the fourth word -- asked, and the machine could not answer
    (#599) -- which run-x86_64.sh counts and lists in this shape alone."""
    if "WRONG" in text or "FAIL" in text or "NOT ASKED" in text or "] UNKNOWN —" in text:
        return None
    bad = ["?!"] if "?!" in text else []
    for w in WORD.findall(text):
        core = w.rstrip(".'")
        bare = core.replace("'", "")
        if CAPS.match(core) and len(core) >= 3 and bare not in NAMES and not SIGNAL.match(bare):
            bad.append(core)
    return bad or None


def summary_breaks(texts):
    """#1106: of the strings of one statement, the summary that can say fewer
    arms passed than were asked without saying WRONG, or None.  Every summary
    of a string is read, not only its first."""
    for text in texts:
        for m in SUMMARY.finditer(text):
            n, of = m.group(1), m.group(2)
            if n.isdigit() and of.isdigit():
                if int(n) != int(of) and "WRONG" not in text:
                    return text
            elif "WRONG" in text:
                continue
            elif "%s" not in text[m.end():] or not any("WRONG" in t for t in texts):
                return text
    return None


def check(path):
    """The strings of `path' that break the words rule, the summaries that
    break #1106's, and how many summaries it read -- a string with two counts
    two; None when it cannot be read."""
    try:
        src = open(path, encoding="utf-8", errors="replace").read()
    except OSError as e:
        print("self-test-words: cannot read %s: %s" % (path, e))
        return None
    return check_source(src, os.path.relpath(path, ROOT))


def check_source(src, name):
    """check() of a source given as text, `name' saying where it comes from:
    a file's, or one of FORMS, which are asked the way the files are."""
    lines = src.split("\n")
    found, statements = [], {}
    for first, last, text, marked, stmt in strings(src):
        statements.setdefault(stmt, []).append((first, text))
        bad = breaks(text)
        if bad is None or marked:
            continue
        if any(MARK in s for s in lines[first - 1:last]):
            continue
        found.append("%s:%d: %s -- %s" % (name, first, " ".join(sorted(set(bad))),
                                          text.replace("\\r\\n", "")[:120]))
    summaries, seen = [], 0
    for ss in statements.values():
        seen += sum(len(SUMMARY.findall(t)) for _, t in ss)
        text = summary_breaks([t for _, t in ss])
        if text is not None:
            first = [f for f, t in ss if t == text][0]
            summaries.append("%s:%d: says no WRONG when fewer arms passed than were asked -- %s"
                             % (name, first, text[:120]))
    return found, summaries, seen


def main(argv):
    forms = ""
    if argv[1:] in ([], ["--forms"]):
        wrong = forms_answered_wrongly()
        for named, text in wrong:
            print("self-test-words: its own form must be %s and is not: %s" % ("named" if named else "left", text))
        if wrong:
            print("self-test-words: %d of its %d own forms answered wrongly (#1106): it cannot answer"
                  % (len(wrong), len(FORMS)))
            return 2
        forms = ", and its %d own forms answered as they should" % len(FORMS)
        if argv[1:]:
            print("self-test-words: its %d own forms answered as they should (#1106)" % len(FORMS))
            return 0
    files = argv[1:] or sorted(set(p for f in DEFAULT
                                   for p in glob.glob(os.path.join(ROOT, f), recursive=True)))
    found, summaries, unread, seen, seen_files = [], [], 0, 0, 0
    for f in files:
        r = check(f)
        if r is None:
            unread += 1
        else:
            found += r[0]
            summaries += r[1]
            seen += r[2]
            seen_files += 1 if r[2] else 0
    for f in found + summaries:
        print(f)
    if unread:
        return 2
    if found:
        print("self-test-words: %d string(s) say a failure in words of their own, not WRONG (#839): say WRONG, "
              "or mark the line \"/* %s */\" if it is not a verdict, or add a name to the list"
              % (len(found), MARK))
    if summaries:
        print("self-test-words: %d summary line(s) can say fewer arms passed than were asked and no WRONG "
              "(#1106): count only the arms asked, and add  passed == arms ? \"\" : \" -- WRONG\"  to the "
              "line" % len(summaries))
    if found or summaries:
        return 1
    print("self-test-words: every string in %d file(s) keeps the rule (#839), and the %d summary line(s) of "
          "%d file(s) say WRONG when an arm asked did not pass%s (#1106)" % (len(files), seen, seen_files, forms))
    return 0


if __name__ == "__main__":
    # #1118: ablate.sh tells a Script: its arm's accelerator, --kvm or --tcg,
    # which says nothing to a check that boots nothing -- and is no file.
    sys.exit(main([a for a in sys.argv if a not in ("--kvm", "--tcg")]))
