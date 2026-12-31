cmake_minimum_required(VERSION 3.16)

# This directory holds the whole Mach source tree.

set(OSFMK_SRC_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# -ffreestanding for everything built for Uros (#506).
#
# `-fno-builtin' -- which nearly every target below already passes -- says
# "do not assume the builtins are the standard ones".  It never says "there
# is no host C library", and only the second stops GCC's own <stdint.h> from
# ending in `#include_next <stdint.h>' and landing in the build machine's
# glibc.  With __STDC_HOSTED__ at 1 that chain reached 158 of 162 objects on
# x86-64 and 425 of 487 on i386: the integer typedefs of a Mach userland were
# coming from the Linux system that happened to compile it.
#
# 🔑 Set on the DIRECTORY rather than on each target, because the failure is
# one of omission: with 48 targets naming the flag themselves, the forty-ninth
# would be written without it and nothing would say so.  Inherited, a new
# CMakeLists is freestanding before anyone thinks about it, and opting OUT is
# what has to be written down -- which is the direction that leaves a trace.
#
# ⚠️ src/contrib is added from the top-level CMakeLists, not from here, so
# musl does not inherit this.  It is a hosted C library and builds as one.
#
# The kernel already passes -ffreestanding AND -nostdinc; inheriting a flag it
# sets itself is a no-op, and its zero stays zero either way.
add_compile_options(-ffreestanding)

# ── -Wall, which userland did not have (#432 audit) ──────────────────
#
# 🔴 THE KERNEL HAS HAD IT ALL ALONG AND USERLAND HAD NOTHING.  A server's
# compile line carried no -W flag of any kind, so "zero warnings on both
# targets" -- a number this project reports after every change -- was measured
# with the diagnostics switched off for everything outside the kernel.
#
# 🔑 What it was hiding is the class this port exists to find.  printf here is
# declared without a format attribute, so a `%x' on a 64-bit value said
# nothing; the block device server alone had four, each printing the low half
# of an address and calling it the address.  Adding the attribute without
# -Wall would have changed nothing, and -Wall without the attribute would have
# found none of them: the two halves only work together.
# ⚠️ AND THE SUPPRESSIONS ARE THE KERNEL'S, deliberately.  Turning -Wall on
# produced 523 diagnostics on i386 and 190 on x86-64 -- too many to read in
# one sitting, and leaving them would break the "zero warnings" invariant that
# is how a regression gets noticed here.  So the same staging the kernel used:
# -Wall on, the noisy categories named and silenced, and each one removed as
# its findings are cleared.  A suppression that is written down is a debt; a
# missing -Wall is not even that.
#
# 🔴 What is NOT suppressed is the reason for the change: -Wformat, which with
# printf's new format attribute is what catches a 64-bit value printed through
# a 32-bit conversion.  Nor dangling-else, maybe-uninitialized, unused-value,
# address or array-parameter, which name real defects and are few.
#
# 🔴 -Wno-parentheses IS GONE (#504), and it was 77% of the debt.
#
# It was hiding 463 diagnostics across the two targets and 443 of them were
# ONE line of migcom, emitting `x + 3 & ~3' for a round-up.  That is why the
# suppression existed and why removing it had to wait for the generator: the
# emitted files are rewritten on every build, so fixing them would have lasted
# until the next one.
#
# ⚠️ It also turns -Wdangling-else back on, which gcc folds into this switch --
# ten of them, all in migcom's own source.
#
# 🔴 -Werror, WHICH IS THE GUARD #504 ASKED FOR (#504).
#
# That issue ends: "a warning appearing in generated output should fail
# something rather than scroll past".  The obvious reading is a check on the
# generated files, and it is the wrong one -- not every stub goes through
# cmake/mig.cmake, several CMakeLists call migcom themselves, and a guard that
# covers some of the subject is the shape #485 named: worse than none, because
# it answers about the wrong thing without failing.
#
# Both trees build clean today, so the complete guard is also the simplest one.
# What it protects is not a number: it is that "zero warnings on both targets"
# stays a statement somebody can rely on instead of a thing that used to be
# true.
#
# ⚠️ It will fail on a gcc newer than the one in front of me, when that gcc
# learns a diagnostic this code has always deserved.  That is the guard
# working.  The answer then is to fix what it found or to name the category
# here, beside the four below -- and a category named here is a debt, which is
# the whole reason #432 wrote them down rather than dropping -Wall.
#
# 🔴 AND THE LAST SIX ARE GONE (#569).  What they were hiding, measured with
# them off and then fixed: seven answers stored in variables nobody read --
# two of which were a thread resumed with no register state and a
# thread_terminate that could fall out of the function after the stack had
# been freed -- twelve functions nothing called, a measurement taken and
# dropped, a disabled test kept alive by a comment that had stopped being
# true, and one out-parameter whose type the caller had guessed.
#
# ⚠️ Two of the six were suppressing NOTHING: -Wno-missing-braces and
# -Wno-strict-aliasing found zero on either target.  A debt somebody paid and
# nobody wrote off, which is the quiet failure mode of a staged suppression --
# it outlives its reason without saying so.
#
# There is nothing named here any more, so the rule is simple again: the
# userland builds with -Wall and it builds clean.
add_compile_options(-Wall -Werror -Wold-style-definition -Wold-style-declaration)

# The ODE export directory uses pseudo-symlinks ("link ppc") for mach/machine.
# Create a real symlink in the build tree instead: mach/machine -> the
# target architecture's mach headers (#404 made it per-target; it was
# hardcoded to i386 behind a never-refreshed EXISTS guard before).
# This is shared by all subprojects via ${CMAKE_BINARY_DIR}/generated/include.
set(GEN_MACH_MACHINE "${CMAKE_BINARY_DIR}/generated/include/mach/machine")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/include/mach")
file(REMOVE "${GEN_MACH_MACHINE}")
file(CREATE_LINK
  "${CMAKE_SOURCE_DIR}/src/mach_kernel/mach/${UROS_TARGET_ARCH}"
  "${GEN_MACH_MACHINE}"
  SYMBOLIC)

# For now we build only the host tools we need (mig/migcom, base libraries).

# #406: the userland — host tools, libraries, servers, tests, commands — is
# i386-only until the x86-64 port carries it across (its own contracts:
# #414 musl, #421-#431).  An x86-64 build is the kernel alone for now, so
# the kernel's own CMakeLists can build its boot stub (#406) against an
# otherwise-empty tree.  Guard everything that is not the kernel on i386.
set(UROS_USERLAND_ARCH_OK FALSE)
if(UROS_TARGET_ARCH STREQUAL "i386")
  set(UROS_USERLAND_ARCH_OK TRUE)
endif()

# migcom is a HOST tool, not target code (#416): it runs on the build machine
# and generates stubs for whatever architecture this build directory targets.
# It used to be reachable only through lib/, which is gated on i386 below --
# so the x86-64 kernel could not run mig at all, and nine machine-independent
# sources failed on generated headers that had never been generated.
#
# Gated on the KERNEL, not on OSFMK_BUILD_TOOLS: since #416 migcom is not an
# optional convenience but a build dependency of the kernel, which cannot be
# assembled without the stubs it generates.  A configuration with the kernel
# on and tools off used to produce a build that simply had no mig, and said
# so only as "No target migcom" from inside a generator expression.
#
# Added once: lib/CMakeLists.txt adds it too, and only when that whole
# directory is in the build.
set(_uros_migcom_from_lib FALSE)
if(OSFMK_BUILD_TOOLS AND UROS_USERLAND_ARCH_OK)
  set(_uros_migcom_from_lib TRUE)
endif()
if(OSFMK_BUILD_KERNEL AND NOT _uros_migcom_from_lib)
  add_subdirectory(lib/migcom)
endif()

# The BAR decode's unit test, on the build machine (#427).
#
# Beside migcom because it is the same kind of thing: a host binary, built in
# every configuration rather than behind the userland gate.  It is here and not
# beside hal_server because it needs nothing hal_server needs -- the decode is
# a pure function, and keeping the test where the server is would have made it
# arrive only on the target where the server already builds.
add_subdirectory(tests/pci_bar_test)

# The reading of a module's declaration, on the build machine (#964): a pure
# function too, compiled into hal_server and judged here.
add_subdirectory(tests/chora_drives_test)

# A disk's table of partitions, read on the build machine (#967): libdriver's reader, on
# tables that somebody wrote to be believed.
add_subdirectory(tests/partitions_test)

# uart.so's interrupt handler against a model of the 16550 (#1034): not a pure
# function, so uart.c is compiled against stand-ins for the calls it makes.
add_subdirectory(tests/uart_irq_model)
# ps2_mouse.so against a model of the 8042, on the build machine (#1042).
add_subdirectory(tests/ps2_mouse_model)

if(OSFMK_BUILD_TOOLS AND UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib)
  add_subdirectory(mach_services/lib)
  add_subdirectory(file_systems)
  add_subdirectory(tools/mkbundle)
  add_subdirectory(tools/mkmanifest)
endif()

# mkbundle, for the target whose userland is not complete either (#422).
#
# It is a host tool exactly as migcom is: it reads files and writes an archive
# of fixed-width little-endian records, and knows nothing whatever about the
# machine those files are for.  Sitting in the block above -- gated on the
# architecture whose userland IS complete -- meant an x86-64 build could not
# make a bundle at all, and a bundle is the difference between bootstrap being
# a binary that links and bootstrap being init.
#
# Same shape as the migcom line above, and added the same way: only when the
# block above has not already added it.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tools/mkbundle)

  # And mkmanifest beside it, for the same reason and since #432.
  #
  # It is the same kind of tool -- it reads a text file and writes an archive
  # of fixed-width little-endian records -- and it is now on the critical path
  # rather than an optional extra: a manifest is what turns cap_server from a
  # mechanism into a policy, and a target that cannot compile one has the
  # mechanism and never the policy.
  add_subdirectory(tools/mkmanifest)
endif()

# Kernel build.  Both targets need migcom first: since #416 the x86-64 kernel
# generates its interface stubs with the same host tool i386 does.
if(OSFMK_BUILD_KERNEL)
  add_subdirectory(mach_kernel)
endif()

# The Mach trap stubs, ahead of the gate below (#426).
#
# lib/ as a whole is i386-only, and will be until musl and the servers cross
# (#414, #429).  But the stubs are not a library: they are the one file that
# lets anything at all call the kernel, and every issue behind the gate needs
# them before it can begin.  See lib/libmach/CMakeLists.txt for what it builds
# there and why it is a stage rather than the library.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libmach)
endif()

# The one user image that is not behind the gate below (#422).
#
# Everything in the userland tree needs musl (#414) or libmach (#426), so an
# x86-64 build has nothing at all to load — and the kernel's ELF64 loader, the
# task set-up and the argument block would all be written against nothing.
# boot_probe is a page of assembly with no dependencies of any kind, which is
# what lets it exist before those issues and what keeps it working after them.
add_subdirectory(tests/boot_probe)

# libpthreads, ahead of the gate (#425).
#
# It needs neither musl nor a filesystem: it is Mach threads, a spin lock and
# a stack.  bootstrap does not link without it -- the thread that answers
# service_checkin while the main thread is busy is a pthread -- so it comes
# before every server rather than after the gate that waits for #414.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libpthreads)
endif()

# libnetname, ahead of the gate (#422).
#
# It has no C of its own: it is the MIG stubs of netname.defs, which is what a
# client calls to reach the name server.  bootstrap needs one symbol from it.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libnetname)
endif()

# libcap and libgpu_console, ahead of the gate (#422).
#
# bootstrap uses two symbols from each -- cap_provision/cap_request, and
# gpu_console_init/gpu_console_puts.  ⚠️ libgpu_console is a CLIENT of
# gpu_server, which does not run on this target yet (#427): it builds and it
# will fail to connect, which is what it already does on i386 before
# gpu_server is up.  Not building it would mean a different bootstrap here.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libcap)
  add_subdirectory(lib/libgpu_console)
endif()

# libflipc2 (#552).
#
# ⚠️ Added as a LIBRARY and nothing more: no task in the x86-64 bundle links it
# yet, so this changes what the tree BUILDS and not what a boot runs. ipc_bench
# is what wants it, and it arrives once its child-thread start is written for
# this target -- a library that compiles is not a library that works, and the
# consumer is what tests the producer (libelf was reported done on a host
# compile while no build here consumed it).
#
# ✅ libvfs IS here now (#553).  It was held out because its fs_stat/fs_fstat
# stubs failed their own generated assertion at -m64, and the note here said
# the only ways in were a broken build or padding the .defs to silence two
# routines.  Neither was needed: migcom's arithmetic was already right (#416
# aligns every field before placing it) and what was wrong was the number it
# was given -- `vfs_stat_t' declared as twenty 32-bit words told it the field
# was 4-aligned when the C type is 8-aligned.  Declared as ten 64-bit words it
# is right, and the i386 stubs come out byte-identical.
#
# 🔑 Putting it in the build is half the fix and the half that lasts.  The
# assertions that caught this are #416's, and they can only catch anything on a
# target that COMPILES them: while libvfs was out of this build they were a
# guard nobody ran (#549), which is why a four-byte-short reply sat here
# unnoticed.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libflipc2)
  add_subdirectory(lib/libvfs)
  # libfspager: ext_server links it, and nothing else was holding it out (#498).
  add_subdirectory(lib/libfspager)
endif()

# libposix-uros, the POSIX personality under musl (#414).  After libvfs, which
# it links; its own CMakeLists does nothing without UROS_BUILD_MUSL.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libposix-uros)
endif()

# ipc_bench on x86-64 (#552), beside the tests rather than behind
# OSFMK_BUILD_IPC_BENCH, which is the i386 switch.
#
# ⚠️ Built but NOT in the bundle: servers/bootstrap's bundle is a curated list
# and putting ipc_bench in it changes what every campaign boots. That call wants
# the cost of adding it measured first.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(bench/ipc_bench)
endif()

# libsa_fs and libblk, ahead of the gate (#422).
#
# Stage 2: the filesystem bootstrap reads server images from once the bundle
# has got the first ones running.  ⚠️ libblk is here because libsa_fs uses it,
# not because bootstrap does -- bootstrap references nothing in it.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  # ⚠️ libelf was NEVER configured for this target.  Its ELF64 support was
  # written and checked with a host compile, and reported as done -- while no
  # build here consumed it.  The consumer is what tests the producer.
  add_subdirectory(lib/libelf)
  add_subdirectory(lib/libblk)
  add_subdirectory(file_systems)
endif()

# The dynamic loader and the module loader (#423).
#
# These are not a server, and they are here rather than beside the fleet
# because they are what four of its members are WAITING for: hal_server,
# block_device_server, char_server and gpu_server all link libmodload and
# libdl, and all four load driver plug-ins at runtime.  #429 lists the fleet in
# boot order, which does not show that one library gates four of them.
#
# ⚠️ libdl reads the file image through libelf now instead of parsing it a
# second time, so it must come after libelf above -- that ordering is the
# dependency and not a preference.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(lib/libdl)
  add_subdirectory(lib/libmodload)
  # #963: what a module of chora is written against.
  add_subdirectory(lib/libdriver)
  # And what proves it, which crosses WITH it (#423).  A loader that builds is
  # not a loader that relocates: the three relocation types the driver plug-ins
  # use are checked one at a time, each by a wrong ANSWER rather than a fault.
  add_subdirectory(tests/dl_module)
  add_subdirectory(tests/dl_test)
endif()

# bootstrap, ahead of the gate (#422).
#
# It is init on this target as it is on i386: the first task the kernel starts,
# and the one that creates every server after it.  So it comes before the gate
# for the same reason the six libraries above do -- it needs none of what is
# behind it, and everything behind it needs to be started by it.
#
# The one symbol that used to hold it out was host_load_symbol_table, from
# mach_debug.defs; what kept that .defs from generating was six types in
# mach_debug_types.defs declared as a fixed count of 32-bit words when their
# size follows the pointer width.  See the note in lib/libmach/CMakeLists.txt.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/bootstrap)
endif()

# And the first server, also ahead of the gate (#426).
#
# The gate below is about musl and the C library; the name server needs
# neither.  It links libmach and nothing else, which is precisely the claim
# #426 has to end on -- so it is built here rather than waiting for #414 to
# open the door for a server that does not use what is behind it.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/name_server)
endif()

# And the task that asks the kernel for a fault (#467).
#
# Here rather than behind the gate for the same reason as the name server: it
# links libmach and libpthreads and needs nothing else.  It is ahead of the
# gate and BEHIND libpthreads, because the arm that hands a fault to the task's
# exception port needs a second thread -- a thread suspended in
# exception_raise() cannot be the one that receives the message it just sent.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/fault_test)
endif()

# And the task that takes its own threads out of calls they will not finish
# (#475).  Same placement and the same reason: libmach, libpthreads, and a
# second thread, because every arm of it is one thread acting on another.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/act_test)
endif()

# And the task that claims an interrupt line and gives it back (#457).
#
# 🔑 The only test here that is added on BOTH targets, and deliberately.  The
# two machines answer <device/device_machdep.h> with different machinery, and
# the whole reason the contract names the operation rather than the mechanism
# is that one program above it cannot tell.  Running it on one target would
# measure an implementation.
#
# ⚠️ It is also the only thing that reaches the defect it was written for.
# ds_master_device_intr_unregister() halted i386 -- take_irq() on a line whose
# priority its own register had just set -- and nothing exercised it, because
# the one caller in the tree is a module detach() that core.c reaches only
# when the device table is full.
add_subdirectory(tests/irq_claim_test)

# And the task that divides by zero on purpose (#515).
#
# 🔑 The second test added on BOTH targets, and for a sharper version of the
# same reason.  #515 is the issue where the two machines turned out to be
# losing OPPOSITE halves of the same thing -- i386 panicked on a SIMD numeric
# error it had armed and never received, x86-64 mapped #MF and never armed the
# bit that raises it -- so a program built for one target would have found half
# of it and left the tree looking healthy.  Only the provocation is
# machine-dependent; the question is not.
#
# ⚠️ Placed with irq_claim_test rather than with fault_test, outside the gate:
# what it needs is libmach and libpthreads, which are both behind it already.
add_subdirectory(tests/fperr_test)

# And the task that forks with copy-on-write (#407) -- the fifth clause of that
# issue's done-when, and the only one nothing else exercises.
#
# One thread, unlike the two above: the subject is an address space, and the
# cleanest subject is a child task with nothing running inside it, because
# nothing there can move while it is being read.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/cow_test)
endif()

# And the task that CONTACTS the name server (#426), which is the last clause
# of that issue's done-when and the one nothing else could show.
#
# ⚠️ It goes here, after libnetname above, and not beside the name server: this
# is the CLIENT half.  The server starting proves it can reach bootstrap; only
# a second task sending it a message proves anybody can reach the server, and
# on this target there is no other netname client -- cap_server and proc_server
# are not ported, and bootstrap's own look-up is in stage 2, behind a disk.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/netname_test)
endif()

# #620: who bootstrap gives the master ports to.  Nothing but libmach and
# libpthreads, both above this gate.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/boot_ports_test)
endif()

# #705: the load -t needs, by the same gate and with the same two libraries.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/taskpanic_load)
endif()

# And the POSIX thread suite (#425), which is that issue's whole done-when.
#
# Nothing new has to cross for it: the five libraries it links -- libpthreads,
# libmach, libgpu_console, libcap, libnetname -- are every one of them already
# above this gate for their own reasons.  What was missing was asking.
#
# ⚠️ It is the biggest program on this target by an order of magnitude, and that
# is the point rather than a risk: act_test proves pthread_create works, which
# is one thread created once.  Twenty-three arms of mutexes, condition
# variables, joins, cancellation and thread-local storage prove the library.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/pthread_test)
endif()

# And the first server of the fleet (#495, part of #429).
#
# ⚠️ The issue says cap_server "links libmach and libpthreads and nothing
# else".  It links FIVE -- libcap, libpthreads, libmach, libnetname and
# libgpu_console -- and the conclusion survives only because all five happen to
# be above this gate already, each for its own reason.  Checked rather than
# inherited: the premise was optimistic and the answer was still yes.
#
# It is second in boot order, after the name server, because what comes above
# it asks it for capabilities.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/cap_server)
endif()

# And its test, which crosses WITH the server and not after it (#495).
#
# 🔑 A server that starts and says so is not evidence that it works; cap_test
# is the only thing on either target that asks it for a capability and checks
# the answer.  Landing the server alone would mean landing an unmeasured one.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/cap_test)
endif()

# What a task that dies leaves behind (#513).
#
# 🔑 It is ONE binary that the bundle names TWICE, because a reclaim cannot be
# shown by an absence: "the dead task's regions are gone" and "it never had
# any" are the same observation.  The first run fills the region table and
# exits holding it; the second finds room, or does not.
#
# It needs no capability and no device -- DEVICE_DMA_NO_BDF names neither -- so
# it is placed ahead of cap_server rather than beside the things it resembles,
# and runs on any machine whether or not there is remapping hardware.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/dma_reclaim_test)
endif()

# The block server's -W, a write right only for the partition with the label
# it names (#915): in the bundle for a real machine that keeps its boot log on
# a disk, bootstrap_bundle_log.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/blk_write_label_test)
endif()

# The kernel's log, written to a file on the partition that machine keeps its
# boot log on (#915): bootstrap_bundle_log again.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/bootlog)
endif()

# What the HAL says about a device's regions, and whether one above four
# gigabytes can be reached (#427).
#
# 🔑 Two halves with different requirements, in one program on purpose.  The
# sizes are checked on whatever board is booting -- a size that arrives at all
# is evidence the probe ran, and one that survives a hal_rescan is evidence it
# did not run twice.  The high half needs a device placed above four gigabytes,
# which no board here does by itself and which the invocation in the program's
# header provides.
#
# ⚠️ Splitting them would give the second one its own binary that almost never
# runs, and a check that almost never runs is a check nobody notices losing.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/hal_bar_test)
endif()

# hal_server on x86-64 (#427), and STARTED as of #457.
#
# 🔑 "It compiles" and "it runs" are two steps, and #427 took the first: every
# library it links came across with #423, and lifting it found what a traversal
# finds, at build time.
#
# It was then deliberately absent from bootstrap.conf, because MACH_DEVICE_MASTER
# was 0 here and the kernel implemented none of the fourteen RPCs a discovery
# module needs -- every device_pci_config_read would have answered MIG_BAD_ID
# and the server would have printed `module pci_scan scan failed' on every boot,
# for months.  A known and permanent red line is how a suite stops being read,
# which is exactly what #512 was.
#
# That premise fell with #457: the knob is 1, config space answers by ECAM or by
# the port pair depending on the board, and the server is in the bundle.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/hal_server)
endif()

# block_device_server on x86-64 (#520), and the first task here that moves a
# byte with a device.
#
# 🔑 IT IS NOT HERE FOR ITSELF.  #432's done-when asks that a driver run against
# a real IOMMU domain and that an out-of-domain DMA be blocked and reported --
# and nothing in this target's bundle does DMA at all.  hal_server enumerates
# devices and reads their BARs; the only callers of device_dma_alloc in the tree
# are this server's two modules and ext_server.  So the IOMMU could be built,
# programmed and read back while the property it exists to provide stayed
# undemonstrable for want of anything to demonstrate it on.
#
# ⚠️ And the obvious substitute does not work.  The MSI doorbell #457 makes a
# device write IS a DMA write, but both vendors exclude it: a single-DWORD write
# to FEEx_xxxxh is an interrupt request, "not subjected to DMA remapping (even
# if translation structures specify a mapping for this range)".  See the
# citations in <cpu/iommu_backend.h>.
#
# Nothing was holding it out but this file.  Every library it links is already
# above the gate -- libdl and libmodload came across with #423 precisely because
# four servers were waiting on them, and this is one of the four.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/block_device_server)
  # Two tasks racing one I/O range, on purpose (#538): the presence that
  # twenty green boots cannot be.
  add_subdirectory(tests/io_claim_race)
endif()

# ext_server (#498), and what was actually holding it out.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/ext_server)
endif()

# A file written by one target and read by the other (#498).  The same source
# is built in the i386 half below, which is the whole test: a width the two
# builds of ext_server disagree on shows up as a byte at a named offset.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/xfile_test)
endif()

# Who may mount where, and what a reader takes from a mount's server (#716):
# a libvfs client that serves its own mount, so it needs everything xfile_test
# does and cap_server's library besides.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/mount_test)
endif()

# A notification the kernel did not send is refused (#981): the HAL, a
# pipe_server token and a libflipc2 endpoint, each sent one by a task.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/notify_forge_test)
endif()

# FLIPC v2's rings: the format, the order, and that whoever sleeps is woken (#430).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/flipc_test)
endif()

# The queues that chora's disks are served by: who may have what of one, and what
# becomes of a request (#965).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/blkq_test)
  # And the partitions of those disks: by what names, for whom, and until when (#967).
  add_subdirectory(tests/volume_test)
  # #968: and all of them, whatever the board has, read back in every boot.
  add_subdirectory(tests/disk_test)
  # And the driver of one killed while it is in use (#968).
  add_subdirectory(tests/driver_killed_test)
endif()

# A capability for one PCI function claims it and no other of its class, and
# is derived for a child with the address its parent names (#982).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/pci_function_test)
  add_subdirectory(tests/pci_apart_test)
  add_subdirectory(tests/pci_group_test)
  add_subdirectory(tests/dma_stop_test)	# #619
endif()

# The framebuffer the loader lit, as the kernel publishes it, and the console
# stepping back while a task maps it (#499).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/fb_test)
endif()

# The HAL giving the display device to bootfb, chora's module for the framebuffer
# the loader lit, and bootfb keeping it (#970).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/bootfb_test)
endif()

# The session bootfb serves on its chora's control port for the control plane
# above it, asked as gpu_server asks it (#970).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/display_test)
endif()

# A panic while bootfb holds the framebuffer, read off the screen (#499).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/fbpanic)
endif()

# gpu_server on x86-64 as a client of libgpu_console sees it, where gpu_server
# is built (#499, #970).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK AND OSFMK_BUILD_GPU_SERVER)
  add_subdirectory(tests/gpu_test)
  # And gpustat, for its bench on entry 77: a gpu RPC with its token and on a
  # handle, in one boot (#204).  Built in the i386 half below as well, by
  # OSFMK_BUILD_GPUSTAT there.
  add_subdirectory(cmds/gpustat)
endif()

# The driver's port: what it takes and what it refuses, asked by a task that
# holds the master port and no device (#964).
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/driver_port_test)
endif()

# A right a server kept must survive the server's next message (#583): the
# loop in libmach every server runs, asked directly.  Also built in the i386
# half below -- the loop is the same code on both.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(tests/msg_server_test)
endif()

# char_server on x86-64 (#497), and the question it brings with it.
#
# 🔑 IT IS NOT A PORTING STEP, IT IS AN OWNERSHIP ONE.  This is the target where
# the kernel's console and this server's uart module would both drive COM1, and
# on i386 that costs 25% of the acceptance smoke -- 13 failures in 53 runs, every
# one of them two writers interleaving within a line (#544).  The sentence in
# modules/uart.c that says the two "coexist ... without collision" is refuted by
# those specimens and does not survive this issue.
#
# It could not be asked until #568.  Until then the serial port was the only
# output this kernel had, so giving it away made the kernel mute -- every
# self-test verdict, every panic.  With a framebuffer console the kernel has
# somewhere else to speak, and the port can go to the driver it belongs to.
#
# Nothing else was holding it out but this file: every library it links --
# libcap, libdl, libelf, libgpu_console, libmodload, libpthreads -- is already
# above the gate, and #423 brought the module loader across precisely because
# four servers were waiting on it.  This is another of the four.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK AND OSFMK_BUILD_CHAR_SERVER)
  add_subdirectory(servers/char_server)
  # And the client that asks it for a character each way (#497).  There was
  # none on this target: char_server publishes "char" and nobody looked it up,
  # so "the server starts" was the whole of what a boot could show.
  add_subdirectory(tests/char_test)
  # And the one that subscribes to the 8042's keyboard and mouse (#1057),
  # bundled only with UROS_BUNDLE_PS2.
  add_subdirectory(tests/input_test)
endif()

# gpu_server on x86-64 (#499).  Its client crossed long before it: libgpu_console
# is above the gate, and char_server links it.  The server links libmodload,
# libdl, libpthreads, libmach, libnetname and libcap, every one of them above
# the gate too, so only this file held it back.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK AND OSFMK_BUILD_GPU_SERVER)
  add_subdirectory(servers/gpu_server)
endif()

# proc_server and the program that exercises it (#496).  The server links
# libmach and libpthreads, with no C library under it, and it stands ahead of
# the musl programs below because every one of those registers with it.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/proc_server)
  add_subdirectory(tests/sig_test)
endif()

# pipe_server, the witness of a pipe's ends (#904): it learns from its tokens
# that the last holder of an end has gone.  libmach and libnetname, no C
# library; the musl programs below ask it for every pipe they make.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/pipe_server)
endif()

# exec_server and the images it is asked for (#421).  hello_exec has no library
# of any kind and exercises the stack layout and nothing else.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK)
  add_subdirectory(servers/exec_server)
  add_subdirectory(tests/hello_exec)
  # #963: images of another machine, which exec_server must refuse, and a
  # position-independent one that names no dynamic linker, which it relocates.
  add_subdirectory(tests/elf32_probe)
  add_subdirectory(tests/hello_pie)
  # #963: chora, one program for every device, which exec_server starts on
  # the device whoever found it names, its first module, and the test that
  # starts it.
  add_subdirectory(servers/chora)
  add_subdirectory(tests/chora_test)
  # #973: libmodload's test, two pools with a module of the same file name.
  add_subdirectory(tests/modload_test)
endif()

# The textbook program, static against musl, the first of the kind on this
# target (#414), and its dynamic twin.
if(OSFMK_BUILD_KERNEL AND NOT UROS_USERLAND_ARCH_OK AND UROS_BUILD_MUSL)
  add_subdirectory(tests/hello_world)
  add_subdirectory(tests/hello_dyn_world)
  # #917: mach_error() in a program of musl, static and dynamic.
  add_subdirectory(tests/mach_error_test)
  # #929: a program linked -static with a plain -lc, as a foreign build would.
  add_subdirectory(tests/static_lc_test)
  add_subdirectory(tests/musl_test)
  add_subdirectory(tests/time_test)
  # #945: what a forked child holds of its parent's per-task port.
  add_subdirectory(tests/fork_cap_test)
  # #948: a forked child's write on the terminal it inherited; typed at ush.
  add_subdirectory(tests/fork_tty_test)
  # #430: a file by FLIPC's fast path and by Mach, in flipc.conf.
  add_subdirectory(bench/flipc_bench)
  add_subdirectory(cmds/ush)
endif()

# Everything below is userland; skip it wholesale on a non-i386 target.
if(NOT UROS_USERLAND_ARCH_OK)
  message(STATUS "userland skipped: ${UROS_TARGET_ARCH} builds the kernel only (#406)")
  return()
endif()

# Build bootstrap server
if(OSFMK_BUILD_BOOTSTRAP)
  add_subdirectory(servers/bootstrap)
endif()

# Build default pager server
if(OSFMK_BUILD_DEFAULT_PAGER)
  add_subdirectory(servers/default_pager)
endif()

# Build hello server (test/demo server)
if(OSFMK_BUILD_HELLO_SERVER)
  add_subdirectory(servers/hello_server)
endif()

# Build exec_server (userspace ELF loader / process spawner, #228)
if(OSFMK_BUILD_EXEC_SERVER)
  add_subdirectory(servers/exec_server)
endif()

# Build hello_exec test binary (#228 v0.1.0 acceptance)
if(OSFMK_BUILD_HELLO_EXEC)
  add_subdirectory(tests/hello_exec)
endif()

# Build hello_dyn — first dynamically-linked binary (#234 Phase 7).
if(UROS_BUILD_MUSL)
  add_subdirectory(tests/hello_dyn)
endif()

# Build fd_exec_test (#262 step 3: execve fd-inheritance smoke target)
if(UROS_BUILD_MUSL)
  add_subdirectory(tests/fd_exec_test)
endif()

# Build hello_world (#286: standard printf-to-ctty hello world)
if(UROS_BUILD_MUSL)
  add_subdirectory(tests/hello_world)
endif()

# Build hello_dyn_world (#289: dynamic twin of hello_world — verifies the
# dynamic clean-exit/reap path through ld-musl + the umbrella libc.so)
if(UROS_BUILD_MUSL)
  add_subdirectory(tests/hello_dyn_world)
endif()

# Build pthread_min (#291: minimal musl pthread regression — proves
# pthread_create works without any -Wl,-u clone workaround)
if(UROS_BUILD_MUSL)
  add_subdirectory(tests/pthread_min)
endif()

# Build flipc_bench (#272: standalone libvfs FLIPC v2 A/B benchmark,
# launched from the shell post-boot for quiescent, median-of-N numbers)
if(UROS_BUILD_MUSL)
  add_subdirectory(bench/flipc_bench)
endif()

# Build ush — Uros shell (#275.5).
if(UROS_BUILD_MUSL)
  add_subdirectory(cmds/ush)
endif()

# Build cpustat (#375) — per-CPU load monitor, the first dynamically-linked
# real tool (umbrella libc.so + libmach_core-pic), launched from the shell.
if(UROS_BUILD_MUSL)
  add_subdirectory(cmds/cpustat)
endif()

# Build virtual_terminal_server — VT shell supervisor (#365 phase 2b).
if(UROS_BUILD_MUSL)
  add_subdirectory(servers/virtual_terminal_server)
endif()

# Build libfoo.so + dlopen_test — musl dlopen end-to-end (#234 incr 4)
if(UROS_BUILD_MUSL)
  add_subdirectory(tests/libfoo)
  add_subdirectory(tests/dlopen_test)
endif()

# Build proc_server (POSIX process model owner, #237)
if(OSFMK_BUILD_PROC_SERVER)
  add_subdirectory(servers/proc_server)
endif()

# Build IPC performance benchmark
if(OSFMK_BUILD_IPC_BENCH)
  add_subdirectory(bench/ipc_bench)
endif()

# The standalone AHCI userspace driver (src/ahci_driver) was removed: it was
# superseded by the modular block_device_server/ahci (ahci.so loaded by blk)
# and was no longer deployed in the bundle or on disk.  ext_server's MIG
# ahci_batch stubs now come from block_device_server/ahci/ (identical defs).
# The standalone virtio-blk driver (src/virtio_blk) followed it in #396,
# for the same reason: superseded by block_device_server/virtio_blk
# (virtio_blk.so), the only thing the bundle ever shipped.

# Build modular block device server
if(OSFMK_BUILD_BLOCK_SERVER)
  add_subdirectory(servers/block_device_server)
endif()

# Build HAL server (hardware discovery + device registry)
if(OSFMK_BUILD_HAL_SERVER)
  add_subdirectory(servers/hal_server)
endif()

# Build name server (netname)
if(OSFMK_BUILD_NAME_SERVER)
  add_subdirectory(servers/name_server)
endif()

# Build ext filesystem server (ext2/ext3/ext4)
if(OSFMK_BUILD_EXT2_SERVER)
  add_subdirectory(servers/ext_server)
endif()

# Build pthread test server
if(OSFMK_BUILD_PTHREAD_TEST)
  add_subdirectory(tests/pthread_test)
endif()

# Build capability server (Uros cap_server)
if(OSFMK_BUILD_CAP_SERVER)
  add_subdirectory(servers/cap_server)
endif()

# Build capability negative-test binary
if(OSFMK_BUILD_CAP_TEST)
  add_subdirectory(tests/cap_test)
endif()

# What a task that dies leaves behind (#513).
#
# ⚠️ Unconditional, like kernel242_test and sig_test beside it, and NOT behind
# a nineteenth OSFMK_BUILD_ knob.  The defect it measures is machine-
# independent kernel bookkeeping, so there is no configuration of this target
# where the question stops being worth asking.
add_subdirectory(tests/dma_reclaim_test)

# What the HAL says about a device's regions (#427).
#
# ⚠️ Built here too, and it is not the same experiment.  On this target
# vm_address_t is exactly 32 bits, so a device above four gigabytes can be
# DISCOVERED and named but not mapped -- and that the region record carries the
# whole address anyway is the point: it is fixed at 64 bits on both targets so
# that a machine which cannot reach such a device can still say it is there.
add_subdirectory(tests/hal_bar_test)

# A file written by one target and read by the other (#498) -- the same source
# as in the x86-64 half above.
add_subdirectory(tests/xfile_test)

# A right a server kept must survive the server's next message (#583) -- the
# same source as in the x86-64 half above.
add_subdirectory(tests/msg_server_test)

# Build kernel242_test (#242 no-goto kernel exerciser)
add_subdirectory(tests/kernel242_test)

# Build sig_test (#238 proc_server signal exerciser)
add_subdirectory(tests/sig_test)

# Build gpustat userspace probe for gpu_query_stats (#203)
if(OSFMK_BUILD_GPUSTAT)
  add_subdirectory(cmds/gpustat)
endif()

# Build gpu_server (#194 — userspace GPU/display server)
if(OSFMK_BUILD_GPU_SERVER)
  add_subdirectory(servers/gpu_server)
endif()

# Build char_server (#205 — userspace character device server)
if(OSFMK_BUILD_CHAR_SERVER)
  add_subdirectory(servers/char_server)
endif()
