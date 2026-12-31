cmake_minimum_required(VERSION 3.16)
project(bootstrap_server C)

# ===========================================================================
# MIG: generate server-side stubs for the 4 subsystems
# ===========================================================================

set(MIG_INCLUDE_FLAGS
  -I${UROS_ARCH_INCLUDE}
  -I${CMAKE_SOURCE_DIR}/src/mach_kernel
  -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers
)

# Helper macro: run CPP | migcom to produce server .c and .h from a .defs
macro(mig_server_stub DEFS_FILE STEM OUT_DIR)
  set(_defs  "${DEFS_FILE}")
  set(_srvC  "${OUT_DIR}/${STEM}Server.c")
  set(_srvH  "${OUT_DIR}/${STEM}Server.h")
  set(_usrC  "${OUT_DIR}/${STEM}User.c")
  set(_hdr   "${OUT_DIR}/${STEM}.h")
  set(_mig_pp "${OUT_DIR}/${STEM}.mig.i")
  add_custom_command(
    OUTPUT ${_srvC} ${_usrC} ${_hdr} ${_srvH}
    # #471: uapi first, and no pipe -- see cmake/mig.cmake for why both.
    COMMAND ${CMAKE_C_COMPILER} -E -x c -I${UROS_UAPI_DIR} ${MIG_INCLUDE_FLAGS}
            ${_defs} -o ${_mig_pp}
    COMMAND $<TARGET_FILE:migcom>
        # ⚠️ Which machine the stubs are for (#453/#426).  migcom defaults to
        # i386, so a rule without this generates i386 layout in silence.
        ${UROS_MIG_TARGET_ARGS}
        -header ${_hdr}
        -sheader ${_srvH}
        -user   ${_usrC}
        -server ${_srvC}
        ${_mig_pp}
    DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${_defs}
    COMMENT "MIG: ${STEM}.defs -> ${STEM}Server.c"
    VERBATIM
  )
endmacro()

set(MIG_OUT "${CMAKE_BINARY_DIR}/generated/bootstrap_mig")
file(MAKE_DIRECTORY "${MIG_OUT}")

# 1) bootstrap.defs  (subsystem 999999, ServerPrefix do_)
mig_server_stub(
  "${CMAKE_SOURCE_DIR}/uapi/mach/bootstrap.defs"
  bootstrap  ${MIG_OUT})

# 2) exc.defs  (subsystem 2400, ServerPrefix catch_)
mig_server_stub(
  "${CMAKE_SOURCE_DIR}/uapi/mach/exc.defs"
  exc  ${MIG_OUT})

# 3) notify.defs  (subsystem 64, ServerPrefix do_)
mig_server_stub(
  "${UROS_UAPI_DIR}/mach/notify.defs"
  notify  ${MIG_OUT})

# 4) service.defs  (subsystem 400, ServerPrefix do_)
mig_server_stub(
  "${UROS_UAPI_DIR}/servers/service.defs"
  service  ${MIG_OUT})

# 5) gpu_server.defs (subsystem 4000) — bootstrap is the gpu_text_puts
#    client (#198 log_forwarder).  We only need the user stubs but the
#    macro emits both; the server-side .c is left unused.
mig_server_stub(
  "${CMAKE_SOURCE_DIR}/src/servers/gpu_server/gpu_server.defs"
  gpu_server  ${MIG_OUT})
# 6) device_master.defs -- bootstrap asks the kernel for the driver's port,
#    which it gives the drivers it loads for the HAL (#964).  The user stub
#    alone; the server side is the kernel's.
mig_server_stub(
  "${UROS_UAPI_DIR}/device/device_master.defs"
  device_master  ${MIG_OUT})

set(MIG_SERVER_SOURCES
  ${MIG_OUT}/bootstrapServer.c
  ${MIG_OUT}/excServer.c
  ${MIG_OUT}/notifyServer.c
  ${MIG_OUT}/serviceServer.c
  ${MIG_OUT}/gpu_serverUser.c
  ${MIG_OUT}/device_masterUser.c
)

# ===========================================================================
# Source files
# ===========================================================================

# Core sources (platform-independent)
set(BOOTSTRAP_SOURCES
  bootstrap.c
  service.c
  load.c
  strfcns.c
  # ⚠️ device_read_overwrite.c was here, and is gone rather than moved: it was
  # a private copy of a libmach call, written because the mig_device_read
  # fallback the real wrapper needs was missing from this build.  It is not
  # missing any more -- libmach/syscall_wrappers.c supplies it, calling
  # device_read() which is the same stub under the name this build gives it --
  # and the copy here skipped the trap on the way, which is right for
  # bootstrap's own BDS handle and wrong for a kernel device.  ext_server had
  # the identical file, byte for byte.
  # Issue #186: stage-1 multiboot bundle parser (early-stage server
  # binaries pre-loaded into RAM, removing the need for kernel IDE).
  bundle.c
  # Issue #198: forward bootstrap log output to gpu_server's userspace
  # text path (replaces the kernel VGA console once #199 lands).
  log_forwarder.c
)

# Executable format loaders
# i386: a_out + elf (formats.c selects them; coff/rose/som are for other archs)
# ⚠️ a_out.c only on i386: there is no 64-bit a.out, so x86_64/formats.c names
# elf_switch alone and this file would define a loader nothing points at.
if(UROS_TARGET_ARCH STREQUAL "i386")
  list(APPEND BOOTSTRAP_SOURCES a_out.c)
endif()
list(APPEND BOOTSTRAP_SOURCES elf.c)

# The parser is shared; the rest is the machine's own -- which formats it
# loads, where a task starts, and what it can do with an image besides run it.
list(APPEND BOOTSTRAP_SOURCES parse_args.c)
if(UROS_TARGET_ARCH STREQUAL "i386")
  list(APPEND BOOTSTRAP_SOURCES
    i386/boot_dep.c
    i386/boot_files.c
    i386/set_regs.c
    i386/formats.c
  )
else()
  list(APPEND BOOTSTRAP_SOURCES
    x86_64/boot_dep.c
    x86_64/boot_files.c		# what the bundle has not is under "/" (#968)
    x86_64/set_regs.c
    x86_64/formats.c
  )
endif()

# ===========================================================================
# Build target: Mach standalone executable
# ===========================================================================

# Stubs for symbols normally provided by host libc (-nostdlib build)

add_executable(bootstrap_server
  ${BOOTSTRAP_SOURCES}
  ${MIG_SERVER_SOURCES}
)

add_dependencies(bootstrap_server mig_mach_public_headers)

target_compile_options(bootstrap_server PRIVATE
  -std=gnu11 -fno-builtin  -mstack-protector-guard=global -include stdint.h ${UROS_ARCH_FLAGS} -msse -msse2
)

target_compile_definitions(bootstrap_server PRIVATE
  MACH_IPC_COMPAT=0
)

target_include_directories(bootstrap_server PRIVATE
  # Local sources first (bootstrap.h, exec.h, elf.h)
  ${CMAKE_CURRENT_SOURCE_DIR}
  # MIG generated output (bootstrapServer.h, excServer.h, etc.)
  ${MIG_OUT}
  # Generated includes (mach/machine -> i386 symlink created in src/CMakeLists.txt)
  ${CMAKE_BINARY_DIR}/generated/include
  # Mach services include (sa_mach.h, servers/)
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  # pthread.h and machine/pthread_impl.h
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  # ⚠️ The machine's half of libpthreads, chosen rather than named: AT386 was
  # hardcoded here, and on this target it would have shadowed x86_64's
  # pthread_machdep.h with i386's -- a lock type of the wrong width and a
  # stack-switch sequence in 32-bit assembly.
  ${UROS_LIBPTHREADS_MD}
  # Filesystem headers (file_system.h, externs.h)
  ${CMAKE_SOURCE_DIR}/src/file_systems
  # Kernel headers (mach/, device/, ddb/, i386/) — bootstrap needs kernel-internal
  # extensions (boot_info.h multi-segment support) so kernel must come BEFORE export
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  # Top-level include
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
  # libgpu_console (#199 prep) — printf mirror to gpu_server
  ${CMAKE_SOURCE_DIR}/src/lib/libgpu_console
)

# Link against Mach userspace libraries.
# Use --start-group/--end-group to resolve circular dependencies between
# the Mach libraries (libpthreads -> libmach for MIG stubs, libmach ->
# libpthreads for mig_support).
target_link_libraries(bootstrap_server PRIVATE
  -Wl,--start-group
  libsa_fs
  # What the bundle has not (boot_files.c): i386's is on a disk, whose blocks
  # libsa_fs reads through libblk, and x86-64's is a file under "/" (#968).
  $<IF:$<STREQUAL:${UROS_TARGET_ARCH},i386>,libblk,libvfs$<SEMICOLON>libflipc2>
  libcap
  libgpu_console
  libnetname
  libelf
  libpthreads
  libmach
  -Wl,--end-group
)

# Linker flags: 32-bit static Mach binary, no host libc
target_link_options(bootstrap_server PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib
  -Wl,-e,__start_mach
)

set_target_properties(bootstrap_server PROPERTIES
  OUTPUT_NAME "bootstrap"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin"
)

# ===========================================================================
# The stage-1 bundle, built by the build (#422)
# ===========================================================================
#
# The bundle is what turns this binary into init: the kernel maps it into the
# bootstrap task and says where on argv, and bootstrap reads bootstrap.conf out
# of it and starts what that names.  Without one there is nothing to start,
# which is what "No bootstrap code loaded with the kernel" has been saying on
# this target since the beginning.
#
# ⚠️ Made here and not by scripts/make-bundle.sh, and that is not a rewrite of
# it.  That script describes an i386 system -- twenty servers, two disk stages,
# a bench selector, driver plug-ins -- and every one of those things is a
# REQUIRED_FILE it checks for.  On this target none of them exists yet.  What
# does exist is one server, so the bundle is two entries; and a rule that knows
# when either of them changed is worth more than a script somebody has to
# remember to re-run after a rebuild.  mkbundle is the piece that is shared,
# which is the piece that was worth sharing.

# ===========================================================================
# The root's own manifest (#511)
# ===========================================================================
#
# 🔴 OUTSIDE THE BUNDLE GUARD, DELIBERATELY.  Everything that assembles the
# x86-64 bundle sits inside `if(NOT UROS_TARGET_ARCH STREQUAL "i386")', and
# this rule was written in there first -- so the file existed on one target and
# not the other, and on i386 bootstrap went on being refused a capability for
# the boot device by a policy that had never been compiled.  i386's bundle is
# assembled by scripts/make-bundle.sh out of the export tree, so the manifest
# has to be BUILT on both targets even though only one of them names it here.
set(_BOOTSTRAP_CMF
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/bootstrap.cmf")

add_custom_command(
  OUTPUT ${_BOOTSTRAP_CMF}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${_BOOTSTRAP_CMF}
          ${CMAKE_CURRENT_SOURCE_DIR}/bootstrap.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/bootstrap.manifest
  COMMENT "mkmanifest: bootstrap.manifest -> bootstrap.cmf"
  VERBATIM
)

add_custom_target(bootstrap_manifest ALL DEPENDS ${_BOOTSTRAP_CMF})
add_dependencies(bootstrap_server bootstrap_manifest)

if(NOT UROS_TARGET_ARCH STREQUAL "i386")
  set(_BUNDLE ${CMAKE_BINARY_DIR}/bootstrap.bundle)
  set(_CONF   ${CMAKE_CURRENT_BINARY_DIR}/bootstrap.conf)
  set(_SBIN   ${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin)
  set(_MOD    ${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/modules)

  # The lines that are NOT here are the point: i386's bootstrap.conf names
  # hal_server, block_device_server, default_pager, ext_server and a dozen
  # more, and bootstrap would go looking for each of them in turn.  It names
  # what has crossed: the name server, the task that asks the kernel for a
  # fault (#467), the task that takes its own threads out of calls they will
  # not finish (#475), the task that forks with copy-on-write (#407), and --
  # since #495 -- the first server of the fleet plus the only program on
  # either target that asks it for a capability and checks the answer.
  #
  # ⚠️ The ORDER is load-bearing rather than tidy, and it is least-damage
  # first.  fault_test faults on purpose and act_test kills a thread on
  # purpose; either one, on a kernel that mishandles it, takes the boot down
  # where it stands.  With the name server first, a failure in either can be
  # read as a failure in that one -- put either ahead of it and a #422 result
  # would look like a regression in whatever ran first.
  #
  # netname_test is SECOND, immediately after the server it talks to (#426).
  # It is harmless -- it sends two messages and reads the answers -- so the
  # least-damage rule puts it early; and being right after the name server
  # means that if it fails, the two things that could be at fault are adjacent
  # in the log rather than separated by three programs that fault and kill
  # threads on purpose.
  #
  # ⚠️ And with -w (#744), on both lines that start it, here and in the nodisk
  # bundle below: bootstrap starts nothing after it until it has ended, so its
  # arms [9] and [10] run before cap_server exists.  That is when they ask --
  # whether the kernel takes a key, and whether "cap_server" can be checked in,
  # from a task that starts first -- and without -w the answer would be a race
  # with cap_server, and a test that passes or not by the order of a boot.
  #
  # boot_ports_test follows it, on three lines -- none, -D, -H -D -- because
  # what it asks is what each line's flags give (#620).  Harmless by the same
  # rule: a few RPCs to bootstrap and one write to the console.
  #
  # irq_claim_test appears TWICE, and for the opposite reason to
  # dma_reclaim_test's pair: not because the two halves must observe each
  # other, but because they cannot be in the same place (#511).
  #
  # Its line arms are THIRD, beside netname_test and by the same rule: they
  # only make RPCs and read the answers, so they belong at the harmless end
  # (#457).
  # ⚠️ It is the one entry here whose failure mode is not a wrong line but a
  # MISSING one -- on a kernel where giving an interrupt back halts, nothing
  # after its first line is ever printed, including every entry below it.  That
  # is why it is early rather than last: a halt there is unmistakable, where the
  # same halt at the end would look like a run that simply finished.
  #
  # 🔴 AND ITS MESSAGE-SIGNALLED ARMS ARE AFTER hal_server, because they can no
  # longer be third.  Asking a device for an MSI writes into THAT DEVICE's
  # table, so #511 requires the asker to own the device -- which means a
  # capability from cap_server and, before that, the HAL to say which device
  # exists.  Both start later than third.  Keeping one entry would have meant
  # either losing the halt-detection above or the arms running with nothing
  # they need; the split keeps each half where its own reason puts it.
  #
  # dma_reclaim_test appears TWICE and consecutively, and where the pair sits
  # is decided from both ends (#513).
  #
  # 🔴 AFTER hal_server, because the first of the two has to die as a DRIVER:
  # it registers, claims the host bridge and reports it bound, so that the
  # second can find the device given back.  Ahead of the HAL there would be
  # nothing to register with.  It needs cap_server too -- claiming a device
  # means presenting a capability for its class -- and that is further up
  # still.
  #
  # 🔴 AND BEFORE block_device_server, because the first of the two also exits
  # holding the WHOLE DMA region table.  Behind the block server it would be
  # taking slots from the one task on this target that moves bytes with a
  # device.
  #
  # 🔴 NEITHER LINE CARRIES `-w', AND IT WAS TRIED FIRST.  bootstrap blocks on
  # a `-w' entry until it sends bootstrap_completed() or dies, which gave the
  # ordering the experiment needs -- and gave this pair the power to stop the
  # whole boot.  A run was caught where the holder was waiting on an RPC to a
  # HAL that was waiting for a processor (#522), bootstrap was waiting on the
  # holder, and block_device_server was never started at all.  The two now meet
  # by NAME instead, each registering a port and waiting for the other's, so
  # every consequence of one of them hanging stays inside the pair.
  #
  # 🔑 It is one binary named twice rather than two programs, because the two
  # roles must fill the table by exactly the same code: a checker that
  # allocated differently from the hog would be comparing two measurements
  # instead of taking one twice.  argv[1] picks the role.
  #
  # ⚠️ It has a manifest of its own, and it says the opposite of cap_test's on
  # purpose: that one declares no PCI device so its arm [13] reads back a
  # refusal, and this one declares the host bridge's class so the claim can
  # actually happen.  A mechanism is only shown to be a policy when the same
  # file can say yes and no.
  #
  # pthread_test is FOURTH, and it is the biggest program here by an order of
  # magnitude (#425).  It goes after the two that only send messages and before
  # the three that fault, kill threads and fork on purpose: it does nothing
  # deliberately fatal, so a boot that ends inside it is a finding about the
  # thread library rather than collateral from a neighbour.
  #
  # cow_test is last, and by the strongest form of that same rule rather than
  # by seniority: it is the only entry that asks the kernel for a mechanism no
  # boot on this target has ever used, so it is the one most likely to end the
  # run.  Last means every other verdict is already in the log when it does,
  # and the blame cannot land anywhere else.
  #
  # ⚠️ IT WAS MOVED TO THE BOOT DISK AND MOVED BACK (#520, #521).  Loading it
  # through the block device server works -- it was seen to load from
  # /mach_servers and run every one of its arms -- but not reliably: when the
  # load overlaps cap_test's own use of that server, a task faults with no
  # exception server and the boot degrades.  Two runs each way, and the
  # difference was three extra reads' worth of delay.
  #
  # A default that fails one time in two is worse than one that does not
  # exercise a path: a red line nobody can rely on is how a suite stops being
  # read.  So the disk is built and attached on every boot -- the block device
  # server probes it, finds the partition and publishes it, which is more
  # coverage than the nothing it had -- and the load moves back here until #521
  # is answered.
  #
  # cap_server (#495) is THIRD, and it is the first entry here that is a
  # server rather than a program that finishes: it is placed right after the
  # test that just proved the name service answers, because registering with
  # that service is the whole of its startup.
  #
  # cap_test is placed LATE and not next to its server, against the habit that
  # put netname_test next to the name server.  It waits for cap_server itself
  # -- wait_for_cap_server() spins on netname_look_up with no upper bound --
  # so adjacency buys nothing, and it deliberately hands the kernel a message
  # that must be refused halfway (#442).  That is behaviour from the fault_test
  # end of this list, not the netname_test end, so it is ranked by what it does
  # to the kernel rather than by who it talks to.
  #
  # ⚠️ No `-w' on the name server here: bootstrap waits for it by itself
  # (#492).  The decision lives in parse_config_file(), because this file is
  # one of FOUR that write that same line and a flag remembered in four
  # places is a flag that will be missing from the fifth.
  #
  # ⚠️ And no `-w' on cap_server either, for the opposite reason: the flag
  # exists and cap_server does send bootstrap_completed(), so it would work --
  # and it would be a guard that can never fire, because the only task that
  # needs cap_server up already blocks until it is.  A second guard over the
  # same race hides which one is holding.
  #
  # block_device_server is LAST, and after hal_server rather than merely at the
  # end (#520).  Two rules point the same way for once:
  #
  #   - it needs the HAL.  It looks "hal" up in the name server and calls
  #     hal_register_driver, so ahead of hal_server it would find nothing.
  #
  #   - it is the entry most likely to end the run, which is where cow_test's
  #     rule puts a thing.  It is the first task on this target that touches a
  #     device with DMA: it loads a plug-in, probes PCI, allocates wired pages,
  #     programs a controller and takes an interrupt.  Last means every other
  #     verdict is already in the log when it does.
  #
  # ⚠️ It EXITS when it finds no partitions, and that is correct rather than a
  # failure -- there is nothing to serve.  What it must not do is exit quietly:
  # see the note in block_server.c on #400.
  # ipc_bench, OFF by default -- and MEASURED, not assumed (#552 done-when 8).
  #
  # 🔴 THE ANSWER IS NO, AND THE REASON IS NOT THE COST.
  #
  # Measured: with the entry added, a boot costs +3 seconds of wall clock (11 ->
  # 14) and the bundle grows 342 KB (3008976 -> 3350928 bytes).  Both are
  # nothing.  What decides it is that THE BENCHMARK DOES NOT FINISH: the run
  # ended after 14 seconds with 18 of the benchmark's 67 result lines, cut at
  # the fault-stress suite.
  #
  # 🔑 scripts/run-x86_64.sh ends the run at cow_test's verdict, and says why in
  # its own words: "cow_test ends the run, because it is the LAST ENTRY IN THE
  # BUNDLE".  Putting ipc_bench after cow_test makes cow_test no longer last
  # while it remains the marker, so the new entry is killed where it stands.
  # Line 750 of that script records the same trap springing once already --
  # "making cow_test the marker then cut off act_test".
  #
  # ⚠️ So every campaign would carry a benchmark that runs a quarter of its
  # suites and then dies, and its output would look like a table.  If it is ever
  # to join the default bundle, the harness's end marker has to move with it --
  # that is the work, not this switch.
  #
  # ⚠️ LAST, for cow_test's reason: it is the entry most likely to end the run,
  # so every other verdict is already in the log when it starts.
  option(UROS_BUNDLE_IPC_BENCH
         "Put ipc_bench in the x86-64 bundle (slow; for measuring it)" OFF)

  # 🔴 AND THE BENCH ALONE, WHICH IS HOW JUNE'S NUMBERS WERE TAKEN.
  #
  # The photographs of the July baselines all carry the same three lines:
  #
  #     bundle: 3 entries -- bootstrap.conf, name_server, ipc_bench
  #
  # The benchmark had the machine to itself.  Run inside the ordinary bundle it
  # shares the machine with a dozen tasks doing DMA, page faults and PCI probes
  # WHILE IT MEASURES, and the figures that come out are not comparable with
  # those -- which is exactly the mistake a table of both invites.
  option(UROS_BUNDLE_BENCH_ONLY
         "Bundle only name_server + ipc_bench, the way the baselines were taken" OFF)
  # #537: and which of its suites, in this bundle.  Empty is ipc_bench's own
  # default, every suite -- forty minutes and more.  The disk suite is how the
  # per-page DMA ask is measured on this target, and it needs ext_server, which
  # the bench-only bundle does not have:
  #
  #	cmake -DUROS_BUNDLE_IPC_BENCH=ON -DUROS_BUNDLE_IPC_BENCH_SUITES=disk
  #
  # make-disk-x86_64.sh puts the disk suite's files on the root disk whenever
  # this conf names ipc_bench, so the disk follows the configuration.
  set(UROS_BUNDLE_IPC_BENCH_SUITES "" CACHE STRING
      "Which ipc_bench suites the full x86-64 bundle runs (empty: all)")
  if(UROS_BUNDLE_IPC_BENCH AND UROS_BUNDLE_IPC_BENCH_SUITES)
    set(_IPC_BENCH_LINE "-H ipc_bench ipc_bench ${UROS_BUNDLE_IPC_BENCH_SUITES}\n")
  elseif(UROS_BUNDLE_IPC_BENCH)
    set(_IPC_BENCH_LINE "-H ipc_bench ipc_bench\n")
  else()
    set(_IPC_BENCH_LINE "")
  endif()
  # The image follows the configuration: whenever a bootstrap.conf names
  # ipc_bench, the bundle carries it (#584).  The bench-only conf names it
  # too, and from #552 until #584 it did so without the file unless
  # UROS_BUNDLE_IPC_BENCH was also set -- bootstrap then looked for it on a
  # disk this boot has no driver for, and the run ended in silence.
  if(UROS_BUNDLE_IPC_BENCH OR UROS_BUNDLE_BENCH_ONLY)
    # #744: and its policy, for the raw disk suite's capability -- the FILE,
    # for the reason _CHAR_DEP gives.
    set(_IPC_BENCH_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/ipc_bench.cmf")
    set(_IPC_BENCH_FILE "ipc_bench:${_SBIN}/ipc_bench"
                        "ipc_bench.cmf:${_IPC_BENCH_CMF}")
    set(_IPC_BENCH_DEP  ipc_bench_server ${_IPC_BENCH_CMF})
  else()
    set(_IPC_BENCH_FILE "")
    set(_IPC_BENCH_DEP  "")
  endif()

  # ext_server, UNCONDITIONALLY, and last before char_server (#498).
  #
  # 🔴 NOT BEHIND AN OPTION, AND THAT IS A DECISION RATHER THAN AN OVERSIGHT.
  # char_server and ipc_bench are conditional so that the default boot stays
  # the one earlier measurements were taken on.  This one is not: from #498 on,
  # every x86-64 boot mounts a filesystem, because a server that only starts
  # when somebody asks for it is a server whose regressions are found by the
  # next person who asks.
  #
  # It mounts ahci0a as / and, when present, ahci1a as /mnt/disk2 -- the two
  # AHCI disks make-disk-x86_64.sh builds for #432, each an ext2 written by
  # mke2fs.  Those are the names it has always looked for on i386; nothing here
  # chooses them.
  #
  # ⚠️ LAST of the entries that print through the kernel's console, by
  # cow_test's rule: it is the first task on this target to do filesystem I/O
  # through block_device_server, so it is the one most likely to end the run.
  # It stays ahead of char_server for that entry's own reason -- char_server
  # takes COM1, and everything before it has already been printed.
  #
  # ⚠️ It never exits: it mounts, prints `ext2: ready' and serves.  So
  # run-x86_64.sh's pair for it closes on that line OR on its death, and judges
  # only the first -- otherwise an ext_server that died would leave the run
  # waiting for the watchdog and be read as a wedge.
  #
  # xfile_test follows it TWICE, one binary with two roles (#498).  The READER
  # comes first and looks for the file the OTHER target wrote on /mnt/disk2;
  # on an ordinary boot the disk is fresh and it says NOT ASKED.  The WRITER
  # then leaves this target's own file there.  Boot i386 next with the same
  # disk as its second AHCI drive and its reader finds this one -- that is the
  # crossing, and nothing here has to be reconfigured to make it.  The writer's
  # line has -H: its [11] finds ext_server among the tasks the master host port
  # lists, and asks the kernel its size (#996).

  # char_server, and ONE module of the four (#497).
  #
  # 🔑 uart.so alone, because this issue is about ONE device.  ps2.so and
  # ps2_mouse.so reach the 8042 on ports 0x60/0x64 and console.so wants
  # gpu_server, which has not crossed; bundling them would put three
  # unanswered questions in a run that was asked one.  They join when there is
  # something to say about them.
  #
  # ⚠️ LAST of the ordinary entries, and not for cow_test's reason.  It is last
  # because it is the entry that would take COM1 away from the kernel's
  # console: every line the other seventeen entries print is already out of the
  # port before this one starts, so a first boot shows what char_server does
  # rather than what it does to everybody else's output.
  #
  # ⚠️ ${_IPC_BENCH_LINE} still follows it, and must.  run-x86_64.sh ends a run
  # on the last entry the bundle STARTS, and in a bench bundle that is
  # ipc_bench -- putting anything after it would make the marker fire on an
  # entry that is not the last one, which is the mistake that comment records
  # being made twice already.
  #
  # ⚠️ Conditional, so the DEFAULT bundle is unchanged.  OSFMK_BUILD_CHAR_SERVER
  # is OFF, and a boot without it is byte-for-byte the boot every earlier
  # measurement was taken on -- which is what makes the two comparable.
  if(OSFMK_BUILD_CHAR_SERVER)
    # ⚠️ char_test AFTER char_server, and it waits anyway.  The order in this
    # file decides what bootstrap STARTS first and nothing more -- the test
    # spins on netname_look_up("char") because a started server is not yet a
    # registered one, and an ordering that was relied upon instead would be an
    # interleaving mistaken for an order (run-x86_64.sh records that one).
    set(_CHAR_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/char_test.cmf")
    # #744: char_server's own policy, which grants it revocation notices.
    set(_CHAR_SERVER_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/char_server.cmf")
    set(_CHAR_LINE  "-D char_server char_server\n-D char_test char_test\n")
    set(_CHAR_FILES "char_server:${_SBIN}/char_server"
                    "char_server.cmf:${_CHAR_SERVER_CMF}"
                    "modules/char/uart.so:${_MOD}/char/uart.so"
                    "char_test:${_SBIN}/char_test"
                    "char_test.cmf:${_CHAR_CMF}")
    # 🔑 The FILE for the manifest and the TARGET for the binaries, which is
    # the distinction the comment below the mkbundle arguments was written to
    # record: a target dependency orders the build and never notices that the
    # output changed, so a stale .cmf ships while the export tree holds the
    # new one.
    set(_CHAR_DEP   char_server char_uart_module char_test_bin ${_CHAR_CMF}
                    ${_CHAR_SERVER_CMF})
    # #1057, #1042: the 8042's two modules, ps2.so and ps2_mouse.so, beside
    # uart.so, and input_test, which subscribes to both.  Off, and with a list
    # of its own below, so that every other bundle with char_server is the
    # one it was.
    option(UROS_BUNDLE_PS2
           "The x86-64 bundle boots char_server with ps2.so and ps2_mouse.so (#1057)" OFF)
    if(UROS_BUNDLE_PS2)
      set(_INPUT_CMF
        "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/input_test.cmf")
      list(APPEND _CHAR_FILES "modules/char/ps2.so:${_MOD}/char/ps2.so"
                              "modules/char/ps2_mouse.so:${_MOD}/char/ps2_mouse.so"
                              "input_test:${_SBIN}/input_test"
                              "input_test.cmf:${_INPUT_CMF}")
      list(APPEND _CHAR_DEP   char_ps2_module char_ps2_mouse_module
                              input_test_bin ${_INPUT_CMF})
    endif()
  else()
    set(_CHAR_CMF   "")
    set(_CHAR_LINE  "")
    set(_CHAR_FILES "")
    set(_CHAR_DEP   "")
  endif()

  # #970: gpu_server on x86-64, the control plane above the display's module,
  # and gpu_test, in a list of their own, gpu.conf, which GRUB entry 74 reads:
  # what a chora needs, the HAL leaving no class, so that it starts bootfb on
  # the display, then gpu_server, and gpu_test last, so that its last line
  # ends the run; gpu_test with -H, the master host port, for its [4] to
  # kill the display's driver as an administrator would.  Only in the build
  # with gpu_server, so that the default
  # bundle is the one it was; entry 74 booted without it is a bootstrap that
  # says it cannot find its configuration.
  if(OSFMK_BUILD_GPU_SERVER)
    set(_GPU_SERVER_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/gpu_server.cmf")
    set(_GPU_CONF ${CMAKE_CURRENT_BINARY_DIR}/gpu.conf)
    file(GENERATE OUTPUT ${_GPU_CONF}
         CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server\n-D gpu_server gpu_server\n-H gpu_test gpu_test\n")
    # #204: and gpu_test's manifest, the capabilities on gpu_server's
    # resources its arms use, which nothing grants a task without one.
    set(_GPU_TEST_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/gpu_test.cmf")
    # #204: and gpubench.conf, which GRUB entry 77 reads: gpu_server as in
    # gpu.conf, and gpustat last, timing 20 000 query_stats round trips with
    # their token and as many on a handle opened once with it -- a list of its
    # own, so that the bench does not run beside gpu_test's arms, which read
    # the screen at moments they choose.  gpustat.cmf grants it the device's
    # counters.
    set(_GPUBENCH_CONF ${CMAKE_CURRENT_BINARY_DIR}/gpubench.conf)
    file(GENERATE OUTPUT ${_GPUBENCH_CONF}
         CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server\n-D gpu_server gpu_server\ngpustat gpustat bench 20000\n")
    set(_GPUSTAT_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/gpustat.cmf")
    set(_GPU_FILES "gpu.conf:${_GPU_CONF}"
                   "gpu_server:${_SBIN}/gpu_server"
                   "gpu_server.cmf:${_GPU_SERVER_CMF}"
                   "gpu_test:${_SBIN}/gpu_test"
                   "gpu_test.cmf:${_GPU_TEST_CMF}"
                   "gpubench.conf:${_GPUBENCH_CONF}"
                   "gpustat:${_SBIN}/gpustat"
                   "gpustat.cmf:${_GPUSTAT_CMF}")
    set(_GPU_DEP   ${_GPU_CONF} gpu_server gpu_test_bin ${_GPU_SERVER_CMF}
                   ${_GPU_TEST_CMF} ${_GPUBENCH_CONF} gpustat_bin
                   ${_GPUSTAT_CMF})
  else()
    set(_GPU_FILES "")
    set(_GPU_DEP   "")
  endif()

  if(UROS_BUNDLE_BENCH_ONLY)
    # 🔴 THE SUITES ARE NAMED, AND `scale' IS IN AGAIN (#556).
    #
    # It was left out because on ONE CPU the scaling sweep stopped making
    # progress, at thr=12 to thr=24.  Read then as #352's shape, it was #599's
    # deadlock -- a receiver preempted inside thread_will_wait() holding its
    # own queue's lock, and the sender that would wake it asleep on that lock --
    # fixed by 8310bbc43 on 26/09/2026, after the tree it was seen on.  #556
    # caught it live and verified it by taking the fix out; with the fix the
    # sweep ran to its end in 22 boots of 22, at one processor and at four.
    # The 700 seconds per boot it was said to cost were the watchdog's wait on
    # the wedge: the sweep itself takes about two seconds under KVM.  `fault'
    # and `disk' are out because they are slow and are not the subject;
    # everything else of the 20/06 table is in.
    #
    # ⚠️ The suite goes in bootstrap.conf and NEVER in the kernel's -append: the
    # boot-arg parser reads every character as a flag, and the 'h' of bencH is
    # halt_in_debugger.
    # 🔑 A CACHE VARIABLE, because a measurement usually wants ONE suite.
    #
    # #392 profiles the combined send-and-receive trap, which is the only suite
    # that reaches the mmot hot path -- and it runs sixth.  Under TCG the five
    # before it take longer than any sensible run budget, so the arm that
    # exists to be compared against KVM could not be taken at all.  Naming the
    # suites at configure time turns a forty-minute wait into a two-minute one:
    #
    #	cmake -DUROS_BENCH_SUITES=comb
    #
    # ⚠️ The DEFAULT is the full list and stays the full list.  A build that
    # quietly measured one suite would be the same defect as a benchmark that
    # runs a quarter of its suites and prints a table -- which is the reason
    # UROS_BUNDLE_IPC_BENCH is off by default a few lines above.
    set(UROS_BENCH_SUITES "krpc syscall intra slow inter comb port pp ool flipc2 cc scale"
        CACHE STRING "Which ipc_bench suites the bench-only bundle runs")
    set(_BENCH_SUITES "${UROS_BENCH_SUITES}")
    file(GENERATE OUTPUT ${_CONF}
         CONTENT "name_server name_server\n-H ipc_bench ipc_bench ${_BENCH_SUITES}\n")
  else()
  # proc_server and sig_test (#496) stand right before them, in a bundle line
  # each, because a task that links musl registers with the server on its way
  # to main() and waits ten seconds for it if it is not there.
  #
  # The programs linked against musl (#414), late for cow_test's reason: a task
  # with a whole C library under it has the most new ways of going wrong of
  # anything on this list, and everything above has already spoken when it runs.
  if(UROS_BUILD_MUSL)
    # #945: fork_cap_test forks away from a per-task port, so it ships its
    # manifest, and the .cmf goes with the musl programs because it is built
    # only with them.  The bundle depends on the FILE, as on cap_test's.
    set(_FORKCAP_CMF
      "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/fork_cap_test.cmf")
    set(_MUSL_LINE  "hello_world hello_world\nmusl_test musl_test\nfork_cap_test fork_cap_test\n")
    # #1024: time_test's own list, which GRUB entry 78 reads -- what a program
    # of musl needs before it, as the bundle without a disk has it (cap_server,
    # exec_server and proc_server), and time_test alone after them: nothing
    # else runs while it waits, so its numbers are the waits' own, and no
    # driver takes a device, so that the same list boots a machine's metal.
    set(_TIME_CONF ${CMAKE_CURRENT_BINARY_DIR}/time.conf)
    file(GENERATE OUTPUT ${_TIME_CONF}
         CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-H proc_server proc_server\ntime_test time_test\n")
    set(_MUSL_FILES "hello_world:${_SBIN}/hello_world"
                    "musl_test:${_SBIN}/musl_test"
                    "time_test:${_SBIN}/time_test"
                    "time.conf:${_TIME_CONF}"
                    "fork_cap_test:${_SBIN}/fork_cap_test"
                    "fork_cap_test.cmf:${_FORKCAP_CMF}"
                    "ush:${_SBIN}/ush")
    # hello_exec, hello_dyn_world, the two mach_error programs (#917),
    # static_lc_test (#929), fork_tty_test (#948), the three images of
    # elf32_probe and hello_pie (#963) and the umbrella go on the disk and not
    # in the bundle, and they are here because make-disk-x86_64.sh refuses a
    # disk without them and run-x86_64.sh builds the bundle, not ALL.
    set(_MUSL_DEP   hello_world_bin musl_test_bin time_test_bin ${_TIME_CONF} ush_bin
                    fork_cap_test_bin ${_FORKCAP_CMF}
                    hello_exec_bin hello_dyn_world musl_umbrella
                    mach_error_test_bin mach_error_dyn
                    static_lc_test fork_tty_test_bin elf32_probe
                    hello_pie_bin)
  else()
    set(_MUSL_LINE  "")
    set(_MUSL_FILES "")
    set(_MUSL_DEP   "")
  endif()

  # taskpanic_load is last but for the optional lines, with -H (#705).  On a
  # boot without -t it reads the kernel's command line and ends, so it could
  # sit anywhere; on a -t boot it is the entry that ends the run, on purpose,
  # and that is cow_test's reason for last: every other verdict is already in
  # the log when it does.  -H because host_get_boot_info() asks for the master
  # host port.  The bundle for a real machine, below, carries it too: a real
  # machine ends a boot sooner than any host under TCG, so without it -t would
  # ask there even less.
  # A boot for somebody at the serial line (#414, #501): the servers ush asks
  # for, and ush last.  None of the tests, because they talk over it and take the
  # processors, and char_server here needs OSFMK_BUILD_CHAR_SERVER.  What drives
  # it is scripts/ush-x86_64.py.
  # #1108: gpu_server in the default list, where it is built -- after the HAL,
  # which then leaves the display class alone and starts bootfb on it, as in
  # bootfb.conf; without gpu_server the HAL leaves the display to nobody.
  # fb_test, which claims the display itself and says NOT ASKED with
  # gpu_server registered, is in no list but its own, fb.conf (GRUB entry 76),
  # either way: its count ends that run (run-x86_64.sh's DONE_RE), and in the
  # middle of this list it would end this one early.
  if(OSFMK_BUILD_GPU_SERVER)
    set(_HAL_DISPLAY_LEAVE "")
    set(_GPU_SERVER_LINE "-D gpu_server gpu_server\n")
  else()
    set(_HAL_DISPLAY_LEAVE " --leave 0x03")
    set(_GPU_SERVER_LINE "")
  endif()
  option(UROS_BUNDLE_USH "The x86-64 bundle boots to ush on the serial line" OFF)
  if(UROS_BUNDLE_USH)
    file(GENERATE OUTPUT ${_CONF}
         CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff --leave 0x03\n-D block_device_server block_device_server\n-D ext_server ext_server\n-H proc_server proc_server\npipe_server pipe_server\n-D char_server char_server\nush ush\n")
  elseif(UROS_BUNDLE_PS2 AND OSFMK_BUILD_CHAR_SERVER)
    # #1057: char_server with the 8042's modules, and nothing that talks over
    # the line or takes the processors, for ush's reason above.  input_test
    # last; its two arguments are the motion of one of the script's moves,
    # which the script reads from input_test's own line.
    file(GENERATE OUTPUT ${_CONF}
         CONTENT "name_server name_server\ncap_server cap_server\n-D char_server char_server\ninput_test input_test 4 8\n")
  else()
  file(GENERATE OUTPUT ${_CONF}
       CONTENT "name_server name_server\n-w netname_test netname_test\nboot_ports_test boot_ports_test none\n-D boot_ports_test boot_ports_test device\n-H -D boot_ports_test boot_ports_test both\n-D irq_claim_test irq_claim_test\ncap_server cap_server\npthread_test pthread_test\nmsg_server_test msg_server_test\n-H -D cap_test cap_test\ndl_test dl_test\nfault_test fault_test\nfperr_test fperr_test x87\nfperr_test fperr_test sse\n-H act_test act_test\n-H cow_test cow_test\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff${_HAL_DISPLAY_LEAVE}\n${_GPU_SERVER_LINE}-D pci_function_test pci_function_test\n-D pci_apart_test pci_apart_test holder\n-D pci_apart_test pci_apart_test check\n-D pci_group_test pci_group_test holder\n-D pci_group_test pci_group_test check\n-D driver_port_test driver_port_test\n-D irq_claim_test irq_claim_test msi\n-D dma_reclaim_test dma_reclaim_test holder\n-D dma_reclaim_test dma_reclaim_test check\n-D block_device_server block_device_server\n-D hal_bar_test hal_bar_test\n-D io_claim_race io_claim_race a\n-D io_claim_race io_claim_race b\n-D ext_server ext_server\nxfile_test xfile_test read /mnt/disk2/from_i386.dat\n-H xfile_test xfile_test write /mnt/disk2/from_x86_64.dat\nmount_test mount_test\nmount_test mount_test die\n-H proc_server proc_server\npipe_server pipe_server\nsig_test sig_test\nnotify_forge_test notify_forge_test\n${_MUSL_LINE}-H taskpanic_load taskpanic_load\n${_CHAR_LINE}${_IPC_BENCH_LINE}")
  endif()
  endif()

  # ⚠️ It was briefly six while #476 was being hunted -- three copies of the
  # same image under three names, to multiply the STARTING of a task without
  # adding a second program's behaviour to the measurement.  That was an
  # experiment and is not a configuration: it belongs in the issue and in
  # ~/uros-tests, not in what the build ships.
  # ── The first policy this build has ever shipped (#432) ─────────────
  #
  # 🔴 A .cmf IS WHAT TURNS cap_server FROM A MECHANISM INTO A POLICY, and
  # this target shipped none.  i386 has compiled and shipped manifests for a
  # while -- cpustat, ush, hello_exec, dlopen_test, virtual_terminal_server,
  # through scripts/make-bundle.sh -- so cap_server provisions from them on
  # every i386 boot.  x86-64 shipped none because mkmanifest was built only
  # under UROS_USERLAND_ARCH_OK: the mechanism was absent from this TARGET,
  # not from the system.
  #
  # ⚠️ Which is a correction.  This was first written as "none was ever
  # compiled", reached by a search that could not have found the answer:
  # `find -name "*.cmf" -not -path "*/build*"' looks for compiled output
  # everywhere except where compiled output goes.
  #
  # ⚠️ The bundle entry name must be "<symtab>.cmf" exactly: bootstrap builds
  # that string from the name in bootstrap.conf and looks it up.  A file
  # shipped under any other name is a policy nobody reads, which is worse than
  # no policy because it looks like one.
  set(_CAPTEST_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/cap_test.cmf")
  set(_DMARECLAIM_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/dma_reclaim_test.cmf")
  # #511: the task that drives the disks, which had no policy file and
  # therefore never reached the manifest check at all.
  set(_BDS_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/block_device_server.cmf")
  # #511: the test that owns the network card.  Without its manifest cap_server
  # refuses the card's capability and the test says WRONG (#590).
  set(_IRQ_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/irq_claim_test.cmf")
  # #511: the scanner, which holds the BUS rather than any one device.
  set(_HAL_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/hal_server.cmf")
  # #498: the task that mounts the root.  Without its policy cap_server refuses
  # it the block device, and the mount never happens.
  set(_EXT_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/ext_server.cmf")
  # #716: the task that mounts /mount_test and nothing else, which is what its
  # arms about "/" and "/etc" are refused by.
  set(_MOUNT_TEST_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/mount_test.cmf")
  # #496 and #716: proc_server mounts /proc, and since #716 a mount is a
  # capability its manifest grants.  On i386 the manifest comes off the disk
  # with the image; here a server in the bundle gets only what the bundle holds,
  # and without it /proc was never registered.
  set(_PROC_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/proc_server.cmf")
  # #982: pci_function_test may ask for any one function, and hand one on.
  set(_PCIFN_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/pci_function_test.cmf")
  # #1181: pci_apart_test may ask for any one function.
  set(_PCIAPART_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/pci_apart_test.cmf")
  # #1179: and pci_group_test.
  set(_PCIGROUP_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/pci_group_test.cmf")
  # #619: and dma_stop_test, which lends a buffer as well.
  set(_DMASTOP_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/dma_stop_test.cmf")
  # #499: fb_test may claim one function, the display device, and map it.
  set(_FB_TEST_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/fb_test.cmf")
  # #1125: hal_bar_test may claim the card that --high-bar puts above 4 GiB.
  set(_HAL_BAR_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/hal_bar_test.cmf")
  # #970: display_test may present on a device's display, through its module.
  set(_DISPLAY_TEST_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/display_test.cmf")
  # #963: chora_test's own list, which the GRUB entry that gives bootstrap
  # `-f chora.conf' reads.  Every other bundle entry reads bootstrap.conf,
  # where irq_claim_test owns the network card.  This one runs what a chora
  # needs -- cap_server for its port, exec_server to load it and the HAL to
  # start one on each device, with chora's image from this bundle (#964) --
  # then the disk and the root, and chora_test last, so that its last line
  # ends the run (run-x86_64.sh).  The HAL's line leaves the display and the
  # disk's controller to others here (#970, #914): the card and edu are its
  # choras'.  chora_test's line has -H, the
  # master host port, for its [10] to find the card's chora among the tasks
  # and kill it, as an administrator would (#964).
  # #973: modload_test before it, waited for (-w): libmodload is how a chora
  # fetches its module, and the test's two pools are in the bundle.
  set(_CHORA_CONF ${CMAKE_CURRENT_BINARY_DIR}/chora.conf)
  file(GENERATE OUTPUT ${_CHORA_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x03 --leave 0x010601\n-D block_device_server block_device_server\n-D ext_server ext_server\n-w modload_test modload_test\n-H -D chora_test chora_test\n")
  # #970: bootfb's own list, which the GRUB entry that gives bootstrap
  # `-f bootfb.conf' reads: what a chora needs -- cap_server for its port,
  # exec_server to load it and the HAL to start one on each device -- then
  # bootfb_test, and display_test last, which binds bootfb's session as
  # gpu_server does, so that its last line ends the run.  bootfb is in the
  # bundle's gpu pool, so every other list of this bundle has the HAL leave the
  # display class (--leave 0x03): bootfb takes the display here only, and
  # fb_test keeps it in the default boot.
  set(_BOOTFB_CONF ${CMAKE_CURRENT_BINARY_DIR}/bootfb.conf)
  # #499: fbpanic's own list, which GRUB entry 75 reads: bootfb takes the
  # display as in bootfb.conf, and fbpanic, with the master host port (-H),
  # asks the kernel for its debugger once bootfb holds the screen -- not
  # armed, so the kernel panics, and the way down takes the screen back to
  # draw the panic on.  The panic ends the run.
  set(_FBPANIC_CONF ${CMAKE_CURRENT_BINARY_DIR}/fbpanic.conf)
  # #1108: fb_test's own list, which GRUB entry 76 reads, now that gpu_server is
  # in the default one: the HAL leaving the display class, as the default list
  # did, and fb_test claiming it, mapping the framebuffer and reading the
  # console step back and come back (#499, #1101).  Twice: the first, `beside',
  # is another task, which asks about the display when the second has it (#1125).
  # #1213: and before all of it, waited for (-w), the console's other output:
  # io_claim_race's third role, whose two arms claim COM1, so that what is said
  # beside them would not reach the wire: only the name server runs by then.
  set(_FB_CONF ${CMAKE_CURRENT_BINARY_DIR}/fb.conf)
  file(GENERATE OUTPUT ${_FB_CONF}
       CONTENT "name_server name_server\n-w -D io_claim_race io_claim_race console\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff --leave 0x03\n-D fb_test fb_test beside\n-D fb_test fb_test\n")
  # #619: dma_stop_test's own list, which GRUB entries 82 and 83 read: a
  # capability is revoked, and drivers die, while QEMU's edu has a transfer
  # under way, which it begins 100 ms after it is told to -- so nothing else
  # runs that could keep the processor for that long.  The HAL leaves edu to
  # them.  Twelve drivers, three for each question whose driver dies (#1210 asks
  # the fourth), since one whose end was seen too late is asked again of the
  # next; six tasks that lend it a page, three for each question whose lender dies
  # (#1196, #1216); the one that asks is last, and its last line ends the run.
  set(_STOP_CONF ${CMAKE_CURRENT_BINARY_DIR}/stop.conf)
  file(GENERATE OUTPUT ${_STOP_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff --leave 0x03\n-D dma_stop_test dma_stop_test driver 1\n-D dma_stop_test dma_stop_test driver 2\n-D dma_stop_test dma_stop_test driver 3\n-D dma_stop_test dma_stop_test driver 4\n-D dma_stop_test dma_stop_test driver 5\n-D dma_stop_test dma_stop_test driver 6\n-D dma_stop_test dma_stop_test driver 7\n-D dma_stop_test dma_stop_test driver 8\n-D dma_stop_test dma_stop_test driver 9\n-D dma_stop_test dma_stop_test driver 10\n-D dma_stop_test dma_stop_test driver 11\n-D dma_stop_test dma_stop_test driver 12\n-D dma_stop_test dma_stop_test lender 1\n-D dma_stop_test dma_stop_test lender 2\n-D dma_stop_test dma_stop_test lender 3\n-D dma_stop_test dma_stop_test lender 4\n-D dma_stop_test dma_stop_test lender 5\n-D dma_stop_test dma_stop_test lender 6\n-D dma_stop_test dma_stop_test check\n")
  # #914: the probes' list, which GRUB entry 84 reads: the HAL gives every AHCI
  # controller to a chora with ahci_probe, and every virtio disk of the modern
  # interface alone to one with virtio_blk_probe, and they touch the disks that
  # carry their serial numbers (run-x86_64.sh --probe-disks) and no other.  No
  # server drives a disk here, and no root is mounted.  The probes are in a pool of
  # their own, which the HAL's line has it look in (#965).  In the lists above the
  # bundle's ahci_disks is kept from the disk's controller by --leave 0x010601.
  set(_DISKS_CONF ${CMAKE_CURRENT_BINARY_DIR}/disks.conf)
  file(GENERATE OUTPUT ${_DISKS_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x00ff --leave 0x03 --pool 0x01=probe\n")
  # #978: the network probe's, which GRUB entry 85 reads: the HAL gives each virtio
  # network card to a chora with virtio_net_probe, and it speaks by the two that have
  # its addresses (run-x86_64.sh --probe-net) and by no other.
  set(_NET_CONF ${CMAKE_CURRENT_BINARY_DIR}/net.conf)
  file(GENERATE OUTPUT ${_NET_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x01 --leave 0x00ff --leave 0x03\n")
  # #430: FLIPC v2's own, which GRUB entry 86 reads: the root and what serves it,
  # for flipc_bench's file to go by the fast path and by Mach -- proc_server because
  # it is a program of musl, which waits for that one on its way to main() -- and
  # flipc_test last, whose last line ends the run once flipc_bench's has come too.
  if(UROS_BUILD_MUSL)
    set(_FLIPC_BENCH_LINES "cap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff --leave 0x03\n-D block_device_server block_device_server\n-D ext_server ext_server\n-H proc_server proc_server\nflipc_bench flipc_bench -k\n")
    set(_FLIPC_BENCH_FILE "flipc_bench:${_SBIN}/flipc_bench")
    set(_FLIPC_BENCH_DEP flipc_bench_bin)
  else()
    set(_FLIPC_BENCH_LINES "")
    set(_FLIPC_BENCH_FILE "")
    set(_FLIPC_BENCH_DEP "")
  endif()
  set(_FLIPC_CONF ${CMAKE_CURRENT_BINARY_DIR}/flipc.conf)
  file(GENERATE OUTPUT ${_FLIPC_CONF}
       CONTENT "name_server name_server\n${_FLIPC_BENCH_LINES}flipc_test flipc_test\n")
  # #965: the queues of chora's disks, which GRUB entry 87 reads: the HAL gives every AHCI
  # controller to a chora with ahci_disks, and every virtio disk of the modern interface
  # alone to one with virtio_disk, and blkq_test asks the disks of --queue-disks, by the
  # queue that they serve.  Two tasks lend it a hand: they have windows of their own, and die.
  set(_BLKQ_CONF ${CMAKE_CURRENT_BINARY_DIR}/blkq.conf)
  file(GENERATE OUTPUT ${_BLKQ_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x00ff --leave 0x03\n-D blkq_test blkq_test client 1\n-D blkq_test blkq_test client 2\n-D blkq_test blkq_test\n")
  # #967: the partitions of such disks, which GRUB entry 89 reads: volume_test asks the six
  # of --volume-disks.
  set(_VOLUMES_CONF ${CMAKE_CURRENT_BINARY_DIR}/volumes.conf)
  file(GENERATE OUTPUT ${_VOLUMES_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x00ff --leave 0x03\n-D volume_test volume_test\n")
  # #965: and a file system over them, which GRUB entry 88 reads: ext_server mounts the disks
  # of --queue-root, two of them whole, by their serial numbers, and of the second its
  # partition, by its name (#967); the fourth's it is not to mount.  xfile_test writes on the
  # second; musl_test asks of the root what it asks of the block server's; and what a sync of
  # the third says, whose disk does not empty its own cache, is asked last.
  if(UROS_BUILD_MUSL)
    set(_BLKFS_MUSL_LINE "musl_test musl_test\n")
  else()
    set(_BLKFS_MUSL_LINE "")
  endif()
  set(_BLKFS_CONF ${CMAKE_CURRENT_BINARY_DIR}/blkfs.conf)
  file(GENERATE OUTPUT ${_BLKFS_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x00ff --leave 0x03\n-D ext_server ext_server -P serial:UROS-ROOT:/ -P part:disk2:/mnt/disk2 -P serial:UROS-DISK3:/mnt/disk3 -P part:fourth:/mnt/disk1\n-H proc_server proc_server\npipe_server pipe_server\n-H xfile_test xfile_test write /mnt/disk2/from_x86_64.dat\n${_BLKFS_MUSL_LINE}xfile_test xfile_test unkept /mnt/disk3/unkept.dat\n")
  # #725: and one of 5 GiB whose first four have no room, which GRUB entry 90 reads, with the
  # disks of --queue-root large: xfile_test writes in it, past them, and then up to the
  # largest size that a file may have, and beyond.
  set(_LARGE_CONF ${CMAKE_CURRENT_BINARY_DIR}/large.conf)
  file(GENERATE OUTPUT ${_LARGE_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x00ff --leave 0x03\n-D ext_server ext_server -P serial:UROS-ROOT:/ -P part:large:/mnt/disk2\n-H xfile_test xfile_test write /mnt/disk2/from_x86_64.dat\nxfile_test xfile_test large /mnt/disk2/large.dat\n")
  file(GENERATE OUTPUT ${_FBPANIC_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x010601\n-H fbpanic fbpanic\n")
  file(GENERATE OUTPUT ${_BOOTFB_CONF}
       CONTENT "name_server name_server\ncap_server cap_server\nexec_server exec_server\n-D hal_server hal_server --leave 0x010601\nbootfb_test bootfb_test\ndisplay_test display_test\n")
  set(_CHORA_TEST_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/chora_test.cmf")
  add_custom_command(
    OUTPUT ${_BUNDLE}
    COMMAND $<TARGET_FILE:mkbundle> -o ${_BUNDLE}
            bootstrap.conf:${_CONF}
            chora.conf:${_CHORA_CONF}
            bootfb.conf:${_BOOTFB_CONF}
            fbpanic.conf:${_FBPANIC_CONF}
            fb.conf:${_FB_CONF}
            stop.conf:${_STOP_CONF}
            disks.conf:${_DISKS_CONF}
            net.conf:${_NET_CONF}
            flipc.conf:${_FLIPC_CONF}
            blkq.conf:${_BLKQ_CONF}
            blkfs.conf:${_BLKFS_CONF}
            volumes.conf:${_VOLUMES_CONF}
            large.conf:${_LARGE_CONF}
            cap_test.cmf:${_CAPTEST_CMF}
            dma_reclaim_test.cmf:${_DMARECLAIM_CMF}
            block_device_server.cmf:${_BDS_CMF}
            bootstrap.cmf:${_BOOTSTRAP_CMF}
            hal_server.cmf:${_HAL_CMF}
            irq_claim_test.cmf:${_IRQ_CMF}
            ext_server.cmf:${_EXT_CMF}
            mount_test.cmf:${_MOUNT_TEST_CMF}
            proc_server.cmf:${_PROC_CMF}
            chora_test.cmf:${_CHORA_TEST_CMF}
            pci_function_test.cmf:${_PCIFN_CMF}
            pci_apart_test.cmf:${_PCIAPART_CMF}
            pci_group_test.cmf:${_PCIGROUP_CMF}
            dma_stop_test.cmf:${_DMASTOP_CMF}
            fb_test.cmf:${_FB_TEST_CMF}
            hal_bar_test.cmf:${_HAL_BAR_CMF}
            display_test.cmf:${_DISPLAY_TEST_CMF}
            name_server:${_SBIN}/name_server
            netname_test:${_SBIN}/netname_test
            boot_ports_test:${_SBIN}/boot_ports_test
            irq_claim_test:${_SBIN}/irq_claim_test
            # ⚠️ ONE entry for two configuration lines.  bootstrap resolves a
            # line's path against the bundle, and both lines name the same
            # path -- the roles differ by argv, not by image.  A second copy
            # under a second name would make the hog and the checker two
            # programs that merely look alike.
            dma_reclaim_test:${_SBIN}/dma_reclaim_test
            cap_server:${_SBIN}/cap_server
            pthread_test:${_SBIN}/pthread_test
            msg_server_test:${_SBIN}/msg_server_test
            cap_test:${_SBIN}/cap_test
            dl_test:${_SBIN}/dl_test
            fault_test:${_SBIN}/fault_test
            # ⚠️ One entry for two configuration lines, like dma_reclaim_test
            # above: the arms differ by argv, not by image.  They are separate
            # RUNS because the SIMD arm leaves its faulting thread parked in a
            # second exception_raise() -- a message a second arm in the same
            # task would receive as its own (#515).
            fperr_test:${_SBIN}/fperr_test
            act_test:${_SBIN}/act_test
            cow_test:${_SBIN}/cow_test
            hal_server:${_SBIN}/hal_server
            # #982: after the HAL, whose device list it reads.
            pci_function_test:${_SBIN}/pci_function_test
            # #1181: one entry for its two lines, as dma_reclaim_test.
            pci_apart_test:${_SBIN}/pci_apart_test
            # #1179: and the same.
            pci_group_test:${_SBIN}/pci_group_test
            # #619: and one for the nineteen lines of stop.conf.
            dma_stop_test:${_SBIN}/dma_stop_test
            # #499: after the HAL too, whose device list names the display.
            fb_test:${_SBIN}/fb_test
            # #964: the driver's port, asked with the master port; after
            # the HAL, whose device list gives it a line no device raises.
            driver_port_test:${_SBIN}/driver_port_test
            modules/hal/pci_scan.so:${_MOD}/hal/pci_scan.so
            block_device_server:${_SBIN}/block_device_server
            # #427: last, and after the block server on purpose.  It
            # issues a hal_rescan, and the state a rescan that touched
            # devices would damage is the one where two controllers are
            # BOUND -- so running it before them would be asking the
            # question when the answer cannot be wrong.
            hal_bar_test:${_SBIN}/hal_bar_test
            # #538: ONE image for two lines, like dma_reclaim_test above --
            # the roles differ by argv.  The race only claims and releases a
            # range nobody drives (COM3), so it can sit anywhere; here, after
            # the last driver has claimed its own.  Arm [4] (#577) asks about
            # virtio-blk's window and waits for that claim itself rather than
            # trusting this position.
            io_claim_race:${_SBIN}/io_claim_race
            ext_server:${_SBIN}/ext_server
            # ⚠️ One entry for two configuration lines, like dma_reclaim_test:
            # the roles differ by argv, not by image.
            xfile_test:${_SBIN}/xfile_test
            # #716: after ext_server and the two xfile_test lines, so that "/"
            # is there to be refused to it; it waits for "/" itself as well.
            # ⚠️ One entry for two configuration lines (#574): the second,
            # `die', mounts and terminates itself mounted while the first
            # watches, so the two run together and neither has a `-w'.
            mount_test:${_SBIN}/mount_test
            exec_server:${_SBIN}/exec_server
            proc_server:${_SBIN}/proc_server
            pipe_server:${_SBIN}/pipe_server
            sig_test:${_SBIN}/sig_test
            # #981: after the HAL and pipe_server, both of which it sends a
            # forged notification; it waits for their names itself.
            notify_forge_test:${_SBIN}/notify_forge_test
            # #430: in a list of its own.
            flipc_test:${_SBIN}/flipc_test
            blkq_test:${_SBIN}/blkq_test
            blkq_test.cmf:${CMAKE_BINARY_DIR}/export/uros/${UROS_TARGET_ARCH}/user/manifests/blkq_test.cmf
            volume_test:${_SBIN}/volume_test
            volume_test.cmf:${CMAKE_BINARY_DIR}/export/uros/${UROS_TARGET_ARCH}/user/manifests/volume_test.cmf
            ${_FLIPC_BENCH_FILE}
            taskpanic_load:${_SBIN}/taskpanic_load
            # ⚠️ BOTH drivers now, and ahci.so is here for #432 rather than
            # for its own sake.  It was left out under #520 because
            # modload_load_class() loads whatever is in the class and that
            # issue's staging said one driver at a time.
            #
            # 🔴 What brought it back is a fact about QEMU, not a change of
            # mind: `virtio-blk-pci' is a TRANSITIONAL device, and
            # `iommu_platform=on' -- the property that makes a virtio device
            # honour the IOMMU at all -- is refused on anything but a
            # modern-only one.  QEMU says so on the command line:
            #
            #   VIRTIO_F_IOMMU_PLATFORM was supported by neither legacy nor
            #   transitional device
            #
            # Our virtio driver is the legacy interface -- I/O port BAR0,
            # config at 0x14 -- so it cannot talk to a modern-only device and
            # therefore cannot be placed behind the IOMMU.  #432 needs a
            # driver whose DMA the hardware actually polices, and AHCI is an
            # ordinary PCI bus master with no opt-in to negotiate.
            #
            # 🔑 Which is what #432's own staging said from the start: "one
            # driver at a time, starting with AHCI".
            modules/block/virtio_blk.so:${_MOD}/block/virtio_blk.so
            modules/block/ahci.so:${_MOD}/block/ahci.so
            # #963: the test of the HAL's choras, and a module of the network
            # class no chora is told to load, which a chora that loaded its
            # class would load too.  chora_probe, the card's module, is on the
            # disk and in no pool here (make-disk-x86_64.sh, #964): a card's
            # chora shows a module the HAL read from the disk.
            chora_test:${_SBIN}/chora_test
            # #964: and chora itself, whose image the HAL hands exec_server:
            # a driver starts before any disk is served.
            chora:${_SBIN}/chora
            modules/net/chora_absent.so:${_MOD}/net/chora_absent.so
            # #973: libmodload's test, and its two pools, each with a
            # twin.so and a module of its own.
            modload_test:${_SBIN}/modload_test
            modules/modload_a/twin.so:${_MOD}/modload_a/twin.so
            modules/modload_a/only_a.so:${_MOD}/modload_a/only_a.so
            modules/modload_b/twin.so:${_MOD}/modload_b/twin.so
            modules/modload_b/only_b.so:${_MOD}/modload_b/only_b.so
            # #977: chora's module for QEMU's educational device, which
            # has MSI and no MSI-X table.
            modules/misc/edu_probe.so:${_MOD}/misc/edu_probe.so
            # #964: a module that dies at its start every time, on QEMU's
            # pci-testdev, which the HAL starts again up to its limit.
            modules/misc/crash_probe.so:${_MOD}/misc/crash_probe.so
            # #914: and the probes of an AHCI controller's disks and a virtio one.
            modules/probe/ahci_probe.so:${_MOD}/probe/ahci_probe.so
            modules/probe/virtio_blk_probe.so:${_MOD}/probe/virtio_blk_probe.so
            # #965: and what serves the disks of either to others.
            modules/disk/ahci_disks.so:${_MOD}/disk/ahci_disks.so
            modules/disk/virtio_disk.so:${_MOD}/disk/virtio_disk.so
            # #978: and of a virtio network card.
            modules/net/virtio_net_probe.so:${_MOD}/net/virtio_net_probe.so
            # #970: chora's module for the framebuffer the loader lit, and
            # bootfb.conf's test, which reads the HAL's answer for it.
            modules/gpu/bootfb.so:${_MOD}/gpu/bootfb.so
            bootfb_test:${_SBIN}/bootfb_test
            # and the session it serves, asked as gpu_server asks it.
            display_test:${_SBIN}/display_test
            # #499: and a panic while it holds the screen.
            fbpanic:${_SBIN}/fbpanic
            ${_GPU_FILES}
            ${_CHAR_FILES}
            ${_MUSL_FILES}
            ${_IPC_BENCH_FILE}
    # 🔥 THE FILE AND NOT THE TARGET.  `DEPENDS cap_test_manifest' is an
    # ORDERING dependency: ninja runs that target first and never notices that
    # its output changed, so the bundle went on shipping a stale manifest while
    # the export tree held the new one.  The symptom was a policy denial for a
    # line the source file plainly contained.
    DEPENDS mkbundle ${_CAPTEST_CMF} ${_DMARECLAIM_CMF} ${_BDS_CMF}
            ${_BOOTSTRAP_CMF} ${_HAL_CMF} ${_IRQ_CMF} ${_EXT_CMF}
            ${_MOUNT_TEST_CMF} ${_PROC_CMF} ${_PCIFN_CMF} ${_FB_TEST_CMF} ${_DISPLAY_TEST_CMF}
            ${_HAL_BAR_CMF}
            name_server_bin netname_test_bin boot_ports_test_bin irq_claim_test_bin
            dma_reclaim_test_server cap_server_bin pthread_test_server
            cap_test_server dl_test_bin fault_test_bin fperr_test_bin act_test_bin cow_test_bin hal_server hal_pci_scan_module
            msg_server_test_bin
            block_device_server virtio_blk_module ahci_module
            hal_bar_test_server io_claim_race_bin ext_server_bin xfile_test_bin
            mount_test_bin taskpanic_load_bin
            ${_CHAR_DEP}
            ${_MUSL_DEP}
            exec_server_bin proc_server_bin pipe_server_bin sig_test_bin
            notify_forge_test_bin flipc_test_bin ${_FLIPC_BENCH_DEP}
            blkq_test_bin
            volume_test_bin
            pci_function_test_bin
            pci_apart_test_bin
            pci_group_test_bin
            dma_stop_test_bin
            fb_test_bin
            driver_port_test_bin
            ${_IPC_BENCH_DEP}
            ${_CONF}
            # #964: chora_probe is on the disk, which make-disk-x86_64.sh
            # refuses without it, and run-x86_64.sh builds the bundle, not ALL;
            # and edu_next, the update chora_test gives edu's driver, is too,
            # and host_bridge_one_too_long and host_bridge_wrong_ops, which the
            # HAL must refuse, and edu_again and crash_probe_update, chora_test
            # [16]'s and [18]'s updates.
            ${_CHORA_CONF} ${_CHORA_TEST_CMF} chora_test_bin
            chora_probe_module chora_absent_module chora_bin
            modload_test_bin modload_test_twin_a modload_test_twin_b
            modload_test_only_a modload_test_only_b
            edu_probe_module crash_probe_module edu_next_module ahci_probe_module
            virtio_blk_probe_module virtio_net_probe_module
            ahci_disks_module virtio_disk_module
            ${_DISKS_CONF} ${_NET_CONF} ${_FLIPC_CONF} ${_BLKQ_CONF} ${_BLKFS_CONF}
            ${_VOLUMES_CONF} ${_LARGE_CONF}
            host_bridge_one_too_long_module host_bridge_wrong_ops_module
            edu_again_module crash_update_module
            ${_BOOTFB_CONF} ${_FB_CONF} ${_STOP_CONF} bootfb_module bootfb_test_bin display_test_bin
            ${_FBPANIC_CONF} fbpanic_bin
            ${_GPU_DEP}
    COMMENT "Bundle: bootstrap.conf + 15 tasks + hal_server + block_device_server + ext_server"
    VERBATIM)

  add_custom_target(bootstrap_bundle ALL DEPENDS ${_BUNDLE})

  # 🔴 AND A BUNDLE THAT CANNOT REACH A DISK, FOR A REAL MACHINE (#595).
  #
  # The bundle above starts block_device_server with the AHCI and virtio
  # drivers, and its tests write scratch blocks (cap_test [14] and [27], #596)
  # and claim the interrupts, BARs, I/O ports and DMA of the devices they find.
  # Under QEMU those devices are QEMU's; on omen they are the owner's disks and
  # controllers.  This one keeps what drives no device: the IPC, thread,
  # activation, fault, FPU, loader and copy-on-write tests, cap_server, the HAL
  # (which only reads configuration space) and char_server, which owns the
  # keyboard.  scripts/make-baremetal-x86_64.sh puts it on its image, and asks
  # for it by name: it is not part of ALL.
  set(_NODISK_BUNDLE ${CMAKE_BINARY_DIR}/bootstrap-nodisk.bundle)
  set(_NODISK_CONF   ${CMAKE_CURRENT_BINARY_DIR}/bootstrap-nodisk.conf)
  file(GENERATE OUTPUT ${_NODISK_CONF}
       CONTENT "name_server name_server\n-w netname_test netname_test\nboot_ports_test boot_ports_test none\n-D boot_ports_test boot_ports_test device\n-H -D boot_ports_test boot_ports_test both\ncap_server cap_server\npthread_test pthread_test\nmsg_server_test msg_server_test\ndl_test dl_test\nfault_test fault_test\nfperr_test fperr_test x87\nfperr_test fperr_test sse\n-H act_test act_test\n-H cow_test cow_test\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff\n-H proc_server proc_server\npipe_server pipe_server\nsig_test sig_test\n${_MUSL_LINE}-H taskpanic_load taskpanic_load\n${_CHAR_LINE}")
  add_custom_command(
    OUTPUT ${_NODISK_BUNDLE}
    COMMAND $<TARGET_FILE:mkbundle> -o ${_NODISK_BUNDLE}
            bootstrap.conf:${_NODISK_CONF}
            bootstrap.cmf:${_BOOTSTRAP_CMF}
            hal_server.cmf:${_HAL_CMF}
            proc_server.cmf:${_PROC_CMF}
            name_server:${_SBIN}/name_server
            netname_test:${_SBIN}/netname_test
            boot_ports_test:${_SBIN}/boot_ports_test
            cap_server:${_SBIN}/cap_server
            pthread_test:${_SBIN}/pthread_test
            msg_server_test:${_SBIN}/msg_server_test
            dl_test:${_SBIN}/dl_test
            fault_test:${_SBIN}/fault_test
            fperr_test:${_SBIN}/fperr_test
            act_test:${_SBIN}/act_test
            cow_test:${_SBIN}/cow_test
            hal_server:${_SBIN}/hal_server
            modules/hal/pci_scan.so:${_MOD}/hal/pci_scan.so
            exec_server:${_SBIN}/exec_server
            proc_server:${_SBIN}/proc_server
            pipe_server:${_SBIN}/pipe_server
            sig_test:${_SBIN}/sig_test
            taskpanic_load:${_SBIN}/taskpanic_load
            ${_CHAR_FILES}
            ${_MUSL_FILES}
    DEPENDS mkbundle ${_BOOTSTRAP_CMF} ${_HAL_CMF} ${_PROC_CMF}
            name_server_bin netname_test_bin boot_ports_test_bin cap_server_bin pthread_test_server
            msg_server_test_bin dl_test_bin fault_test_bin fperr_test_bin
            act_test_bin cow_test_bin hal_server hal_pci_scan_module
            taskpanic_load_bin
            ${_CHAR_DEP}
            ${_MUSL_DEP}
            exec_server_bin proc_server_bin pipe_server_bin sig_test_bin
            ${_NODISK_CONF}
    COMMENT "Bundle for a real machine: nothing in it reaches a disk (#595)"
    VERBATIM)
  add_custom_target(bootstrap_bundle_nodisk DEPENDS ${_NODISK_BUNDLE})

  # ── A real machine that keeps its boot log on a disk (#915) ───────────
  #
  # lapsus clears its memory when it resets, so ramoops keeps nothing there,
  # and its log has to go to a disk: one partition, an ext2 labelled
  # UROS_LOG_LABEL, on a machine whose other disks are somebody's.  So this is
  # the bundle above and the block server, started with -W: a write right only
  # for the partition with that label (blk_write_label_test checks it), and
  # ext_server mounting that partition at /log by its label, under a manifest
  # that grants it that partition and that path alone; and bootlog, second
  # after the name server so that it reads the kernel's log as early as it can,
  # writing it to /log/boot-N.txt.  The AHCI driver alone, as lapsus has no
  # virtio.
  #
  # 🔑 The block server LAST, and its clients ahead of it, waiting for the
  # names they want: with a line after it bootstrap enters stage 2 and waits
  # for "disk0a", and "disk0" is the first disk with a device present, whose
  # partitions on lapsus are Windows's -- none of them published, so stage 2
  # would wait for ever.
  set(UROS_LOG_LABEL "UROSLOG" CACHE STRING
      "The ext2 label of the partition a real machine keeps its boot log on (#915)")
  set(_LOG_BUNDLE ${CMAKE_BINARY_DIR}/bootstrap-log.bundle)
  set(_LOG_CONF   ${CMAKE_CURRENT_BINARY_DIR}/bootstrap-log.conf)
  set(_BWL_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/blk_write_label_test.cmf")
  # ext_server under a name of its own, ext_server_log, so that cap_server
  # reads a manifest of its own: the partition with the label, and /log.
  set(_EXT_LOG_MANIFEST ${CMAKE_CURRENT_BINARY_DIR}/ext_server_log.manifest)
  configure_file(${CMAKE_SOURCE_DIR}/src/servers/ext_server/ext_server_log.manifest.in
                 ${_EXT_LOG_MANIFEST} @ONLY)
  set(_EXT_LOG_CMF
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/ext_server_log.cmf")
  add_custom_command(
    OUTPUT ${_EXT_LOG_CMF}
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
    COMMAND $<TARGET_FILE:mkmanifest> -o ${_EXT_LOG_CMF} ${_EXT_LOG_MANIFEST}
    DEPENDS mkmanifest ${_EXT_LOG_MANIFEST}
    COMMENT "mkmanifest: ext_server_log.manifest -> ext_server_log.cmf"
    VERBATIM)
  file(GENERATE OUTPUT ${_LOG_CONF}
       CONTENT "name_server name_server\nbootlog bootlog /log\n-w netname_test netname_test\nboot_ports_test boot_ports_test none\n-D boot_ports_test boot_ports_test device\n-H -D boot_ports_test boot_ports_test both\ncap_server cap_server\npthread_test pthread_test\nmsg_server_test msg_server_test\ndl_test dl_test\nfault_test fault_test\nfperr_test fperr_test x87\nfperr_test fperr_test sse\n-H act_test act_test\n-H cow_test cow_test\nexec_server exec_server\n-D hal_server hal_server --leave 0x020000 --leave 0x01 --leave 0x00ff\n-H proc_server proc_server\npipe_server pipe_server\nsig_test sig_test\n${_MUSL_LINE}-H taskpanic_load taskpanic_load\n${_CHAR_LINE}-D ext_server_log ext_server -p label:${UROS_LOG_LABEL}:/log\nblk_write_label_test blk_write_label_test ${UROS_LOG_LABEL}\n-D block_device_server block_device_server -W ${UROS_LOG_LABEL}\n")
  add_custom_command(
    OUTPUT ${_LOG_BUNDLE}
    COMMAND $<TARGET_FILE:mkbundle> -o ${_LOG_BUNDLE}
            bootstrap.conf:${_LOG_CONF}
            bootstrap.cmf:${_BOOTSTRAP_CMF}
            hal_server.cmf:${_HAL_CMF}
            proc_server.cmf:${_PROC_CMF}
            block_device_server.cmf:${_BDS_CMF}
            blk_write_label_test.cmf:${_BWL_CMF}
            ext_server_log.cmf:${_EXT_LOG_CMF}
            name_server:${_SBIN}/name_server
            netname_test:${_SBIN}/netname_test
            boot_ports_test:${_SBIN}/boot_ports_test
            cap_server:${_SBIN}/cap_server
            pthread_test:${_SBIN}/pthread_test
            msg_server_test:${_SBIN}/msg_server_test
            dl_test:${_SBIN}/dl_test
            fault_test:${_SBIN}/fault_test
            fperr_test:${_SBIN}/fperr_test
            act_test:${_SBIN}/act_test
            cow_test:${_SBIN}/cow_test
            hal_server:${_SBIN}/hal_server
            modules/hal/pci_scan.so:${_MOD}/hal/pci_scan.so
            exec_server:${_SBIN}/exec_server
            proc_server:${_SBIN}/proc_server
            pipe_server:${_SBIN}/pipe_server
            sig_test:${_SBIN}/sig_test
            taskpanic_load:${_SBIN}/taskpanic_load
            blk_write_label_test:${_SBIN}/blk_write_label_test
            ext_server:${_SBIN}/ext_server
            bootlog:${_SBIN}/bootlog
            block_device_server:${_SBIN}/block_device_server
            modules/block/ahci.so:${_MOD}/block/ahci.so
            ${_CHAR_FILES}
            ${_MUSL_FILES}
    DEPENDS mkbundle ${_BOOTSTRAP_CMF} ${_HAL_CMF} ${_PROC_CMF} ${_BDS_CMF}
            ${_BWL_CMF} ${_EXT_LOG_CMF} ext_server_bin bootlog_bin
            name_server_bin netname_test_bin boot_ports_test_bin cap_server_bin pthread_test_server
            msg_server_test_bin dl_test_bin fault_test_bin fperr_test_bin
            act_test_bin cow_test_bin hal_server hal_pci_scan_module
            taskpanic_load_bin
            ${_CHAR_DEP}
            ${_MUSL_DEP}
            exec_server_bin proc_server_bin pipe_server_bin sig_test_bin
            blk_write_label_test_bin block_device_server ahci_module
            ${_LOG_CONF}
    COMMENT "Bundle for a real machine that keeps its boot log on the partition labelled ${UROS_LOG_LABEL} (#915)"
    VERBATIM)
  add_custom_target(bootstrap_bundle_log DEPENDS ${_LOG_BUNDLE})
endif()
