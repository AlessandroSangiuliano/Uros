cmake_minimum_required(VERSION 3.16)
project(libmach C)

# ===========================================================================
# libmach_core (#251) — slim libmach for servers that link musl libc.
#
# Same source set as libmach minus every file that defines a symbol musl
# already provides.  Used by servers migrated to the musl libc path so
# they can link without -Wl,--allow-multiple-definition.  When the last
# server is migrated (Phase 8 of #219), the excluded files are deleted
# from libmach itself and libmach_core gets renamed back to libmach.
#
# Gated by UROS_BUILD_MUSL: no point building a duplicate archive for
# users not on the musl path.
#
# A function, called by both halves of this file (#414): each half has its own
# list of sources and the rest is one thing, so that it is written once.
# ===========================================================================
function(uros_add_libmach_core LIB_SOURCES)
  if(NOT UROS_BUILD_MUSL)
    return()
  endif()

  set(LIBMACH_MUSL_CONFLICTS
    # stdio (musl src/stdio/, src/string/__doprintf)
    "/printf\\.c$"
    "/sprintf\\.c$"
    "/doprnt\\.c$"
    # #917: fprintf_stderr() and vprintf_stderr_func come from
    # libposix-uros (libmach_musl.c) instead, through musl's stderr:
    # mach_error() prints through it.
    "/fprintf_stderr\\.c$"
    # malloc family (musl src/malloc/mallocng)
    "/malloc\\.c$"
    "/sbrk\\.c$"
    # process termination (musl src/exit/)
    "/exit\\.c$"
    # abort wrapper, calls printf+exit; #917: panic() and panic_init() come
    # from libposix-uros (libmach_musl.c) instead: port_obj.c calls panic().
    "/panic\\.c$"
    "/Ovfork\\.c$"         # defines vfork(); musl has its own
    # SSP (musl src/env/__stack_chk_fail.c); init_stack_guard stub
    # is provided by libposix-uros so crt0.c still links cleanly.
    "/stack_protector\\.c$"
    # error reporting (musl src/errno/, src/string/strerror.c).  #917: not
    # error_codes.c, which is Mach's table of error systems, `errors', and
    # no name of musl's: mach_error_string() reads it, and it was left out
    # here with errno.c for its heading alone.
    "/errno\\.c$"
    # POSIX libc bits (musl src/{ctype,env,unistd,stdlib}/)
    "/ctype\\.c$"
    "/getenv\\.c$"
    "/sleep\\.c$"
    # string family (musl src/string/): sa_string.c, the one copy of
    # strcat, strcmp, strcpy, strlen, strncat, strncmp and strncpy (#1041),
    # and strspn.c
    "/sa_string\\.c$"
    "/strspn\\.c$"
    "/strlcat\\.c$"  "/strlcpy\\.c$"
    # numeric conversion (musl src/stdlib/strto*.c)
    "/strtol\\.c$"   "/strtoul\\.c$"
    "/strtoq\\.c$"   "/strtouq\\.c$"
    # i386 assembly conflicts
    "/i386/memset\\.s$"     # memset, bzero  — musl provides
    "/i386/memcpy\\.s$"     # memcpy, memmove, bcopy
    "/i386/ffs\\.s$"        # ffs
    "/i386/gcc\\.s$"        # __divsi3 / __udivsi3 (libgcc provides)
    "/i386/fork\\.s$"       # fork() syscall stub
    # What x86-64 builds from C where i386 has the assembly above.
    "/bcopy\\.c$"    "/memcpy\\.c$"   "/memmove\\.c$"   "/memset\\.c$"
    # musl's strchr is the one in a program of musl (#733).
    "/strchr\\.c$"
  )

  set(LIBMACH_CORE_SOURCES ${LIB_SOURCES})
  foreach(_pat IN LISTS LIBMACH_MUSL_CONFLICTS)
    list(FILTER LIBMACH_CORE_SOURCES EXCLUDE REGEX ${_pat})
  endforeach()

  # The preprocessed i386 .s outputs were appended after running through
  # cpp into ${CMAKE_CURRENT_BINARY_DIR}/generated/asm/*.S.  Filter those
  # too so the i386 stubs above don't sneak back in via the preprocessed
  # path.
  list(FILTER LIBMACH_CORE_SOURCES EXCLUDE REGEX "/generated/asm/(memset|memcpy|ffs|gcc|fork|bzero)\\.s\\.S$")

  # #917, #931: no server half MIG generated.  A server half calls routines
  # its server writes -- do_bootstrap_*, do_mach_notify_*, ds_device_* were 25
  # names nothing defined here, among which #917's three real omissions went
  # unseen -- so the program that answers an interface generates that half in
  # its own build (add_mig_userland_server); libposix-uros does it for the
  # exceptions of every program of musl.  On x86-64 libmach no longer has any
  # to filter; i386's libmach is made by its own path, which keeps them.
  # (mach_msg_server.c is libmach's own receive loop, not a MIG half.)
  list(FILTER LIBMACH_CORE_SOURCES EXCLUDE REGEX "/generated/[^/]*_server\\.c$")

  add_library(libmach_core STATIC ${LIBMACH_CORE_SOURCES})
  add_dependencies(libmach_core mig_device_header mig_mach_public_headers)

  # Mirror libmach's compile + include configuration so the two stay
  # ABI-compatible (same gnu11, same SSE2, same SSP guard mode).
  target_compile_options(libmach_core PRIVATE
    $<$<COMPILE_LANGUAGE:C>:-std=gnu11 -D_BSD -fno-builtin 
                            -mstack-protector-guard=global -include stdint.h>
  )
  target_compile_options(libmach_core PRIVATE ${UROS_ARCH_FLAGS} -msse -msse2)
  target_compile_options(libmach_core PRIVATE
    ${UROS_ARCH_FLAGS}
  )

  target_include_directories(libmach_core BEFORE PUBLIC
    ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
  )
  target_include_directories(libmach_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_BINARY_DIR}/generated/include
    ${CMAKE_SOURCE_DIR}/uapi
    ${CMAKE_SOURCE_DIR}/src/mach_services/include
    ${UROS_ARCH_INCLUDE}
    ${CMAKE_SOURCE_DIR}/src/mach_kernel
    ${CMAKE_SOURCE_DIR}/include
  )

  set_target_properties(libmach_core PROPERTIES
    OUTPUT_NAME "mach_core"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/lib"
  )

  # PIC variant for the umbrella libc.so (#234 incr 2b).  Same slim source
  # set as libmach_core (musl provides the excluded libc symbols), compiled
  # position-independent so the Mach traps + RPC stubs can be folded into
  # libc.so via EXTRA_OBJS.  Flags/includes copied from libmach_core so the
  # two never drift.  The Mach trap is lcall/sysenter (immediate-only) and
  # the SSE2 mem*.s use no absolute relocs → PIC-clean.
  add_library(libmach_core-pic STATIC ${LIBMACH_CORE_SOURCES})
  add_dependencies(libmach_core-pic mig_device_header mig_mach_public_headers)
  set_target_properties(libmach_core-pic PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(libmach_core-pic PRIVATE
    $<TARGET_PROPERTY:libmach_core,COMPILE_OPTIONS>)
  target_include_directories(libmach_core-pic PRIVATE
    $<TARGET_PROPERTY:libmach_core,INCLUDE_DIRECTORIES>)
  set_target_properties(libmach_core-pic PROPERTIES OUTPUT_NAME "mach_core-pic")

  # #396: the objects the musl umbrella must receive LOOSE (see
  # src/contrib/CMakeLists.txt — its --exclude-libs=ALL hides every archive
  # member, and only loose objects keep the Mach surface exported for
  # dynamic tools like cpustat, #375).  Compiled here as an OBJECT library
  # so the umbrella names them as $<TARGET_OBJECTS:...> instead of guessing
  # this target's internal CMakeFiles object paths — which encoded the
  # source depth as __/ segments and broke the day libmach moved.
  # #917: mach_error() and mach_error_string() among them, for a dynamic
  # program; the table they read comes from the archive by reference.
  # #930: and contrib/uros_umbrella_exports.list names what they must export,
  # checked after each link: a name added there and not here fails the build.
  add_library(libmach_export_objs OBJECT
    ${CMAKE_BINARY_DIR}/generated/mach_host_user.c
    ${CMAKE_CURRENT_BINARY_DIR}/generated/asm/mach_traps.s.S
    ${CMAKE_CURRENT_SOURCE_DIR}/mach_error.c
    ${CMAKE_CURRENT_SOURCE_DIR}/mach_error_string.c
  )
  add_dependencies(libmach_export_objs mig_device_header mig_mach_public_headers)
  set_target_properties(libmach_export_objs PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(libmach_export_objs PRIVATE
    $<TARGET_PROPERTY:libmach_core,COMPILE_OPTIONS>)
  target_include_directories(libmach_export_objs PRIVATE
    $<TARGET_PROPERTY:libmach_core,INCLUDE_DIRECTORIES>)

  # #931: no server half MIG generated in either archive, checked each time
  # one is made.  The check first reads a canary made to fail it, so that a
  # check gone blind stops the build as well.
  uros_add_mig_server_half_check(libmach_core)
  uros_add_mig_server_half_check(libmach_core-pic)
endfunction()

# #931: fail the build if a MIG server half is a member of LIB's archive.
function(uros_add_mig_server_half_check LIB)
  if(NOT TARGET mig_server_half_check_canary)
    add_library(mig_server_half_check_canary OBJECT
      ${CMAKE_CURRENT_SOURCE_DIR}/check/mig_server_half_check_canary.c)
    target_compile_options(mig_server_half_check_canary PRIVATE ${UROS_ARCH_FLAGS})
  endif()
  add_dependencies(${LIB} mig_server_half_check_canary)
  add_custom_command(TARGET ${LIB} POST_BUILD
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check/mig_server_half_check.sh --must-refuse
            ${CMAKE_NM} $<TARGET_OBJECTS:mig_server_half_check_canary>
    COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/check/mig_server_half_check.sh
            ${CMAKE_NM} $<TARGET_FILE:${LIB}>
    VERBATIM
  )
endfunction()

# ===========================================================================
# The Mach trap stubs, alone, on a target whose userland is not up yet (#426)
# ===========================================================================
#
# The rest of this file builds a C library: MIG stubs generated from eighteen
# .defs, a startup whose entry trampoline is written in 32-bit assembly, a
# printf, a malloc.  None of that is ready on a new architecture, and none of
# it is what blocks the port -- what blocks the port is that nothing can call
# the kernel at all.
#
# So this half builds the ONE file that is the trap surface.  mach_traps.s is
# `#include <mach/syscall_sw.h>' and nothing else: the list of every trap in
# the system, expanded by the macros in <mach/machine/syscall_sw.h>, which is
# where the whole of #426 lives.  A page of generated stubs, no C, no libc, no
# startup -- linkable by a freestanding image today.
#
# ⚠️ It is a STAGE, and it is named so it cannot be mistaken for the library.
# The day libmach itself builds here (#429, #431) this branch goes and the
# consumers move to `libmach'.  Until then a target that links libmach_traps
# is saying "I want to reach the kernel and I am bringing my own everything
# else", which is exactly what boot_probe is.
# #1041: no strong global defined in two members of libmach.a.  An archive's
# index picks the first definition for every program, and a second is code
# nothing runs; a link that pulls its member as well fails on the two.  The
# build refuses the archive that holds one (cmake/archive-duplicates.cmake),
# where libmach.a is made, for each target: the x86-64 one below returns
# before the end of this file.
function(uros_libmach_refuse_duplicates)
  add_custom_command(TARGET libmach POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DARCHIVE=$<TARGET_FILE:libmach>
            -P ${CMAKE_SOURCE_DIR}/cmake/archive-duplicates.cmake
    COMMENT "Checking libmach.a for a strong global defined twice (#1041)"
    VERBATIM)
endfunction()

if(NOT UROS_TARGET_ARCH STREQUAL "i386")
  set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)
  set(_U ${UROS_UAPI_DIR})

  set(_traps_src ${CMAKE_CURRENT_SOURCE_DIR}/mach_traps.s)
  set(_traps_pp  ${CMAKE_CURRENT_BINARY_DIR}/generated/asm/mach_traps.s.S)

  file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/generated/asm)

  # Same include path the i386 half uses below, minus the parts that only
  # exist once the MIG stubs are generated -- these stubs need none of them.
  # ⚠️ ${UROS_ARCH_INCLUDE} is what makes <mach/machine/syscall_sw.h> and
  # <machine/syscall/syscall.h> resolve to THIS architecture: it holds the
  # two symlinks the top-level CMakeLists creates per build directory.
  add_custom_command(
    OUTPUT ${_traps_pp}
    COMMAND ${CMAKE_C_COMPILER} -E -x assembler-with-cpp -D__ASSEMBLER__
            -I${UROS_UAPI_DIR}
            -I${UROS_ARCH_INCLUDE}
            -I${CMAKE_SOURCE_DIR}/src/mach_kernel
            ${_traps_src} -o ${_traps_pp}
    DEPENDS ${_traps_src}
            ${UROS_UAPI_DIR}/mach/syscall_sw.h
            ${CMAKE_SOURCE_DIR}/src/mach_kernel/mach/${UROS_TARGET_ARCH}/syscall_sw.h
    COMMENT "Preprocessing the Mach trap stubs for ${UROS_TARGET_ARCH}"
    VERBATIM
  )
  set_source_files_properties(${_traps_pp} PROPERTIES GENERATED TRUE)

  # ── The MIG stub surface (#426) ──────────────────────────────────────
  #
  # Everything in libmach above the traps reaches <mach/mach_interface.h>,
  # which is generated from mach.defs and does not exist until mig has run.
  # That one missing header is what stops mach_init.c, mig_support.c and the
  # mach_msg_* wrappers -- and it reports itself as a missing FILE, which
  # names the symptom rather than the generator nobody invoked.
  set(UROS_MIG_USERLAND_INCLUDES
      -I${UROS_ARCH_INCLUDE}
      -I${_K})

  set(_MIG_OUT ${CMAKE_BINARY_DIR}/generated)
  set(_DEFS
    ${_U}/mach/mach.defs
    ${_U}/mach/mach_port.defs
    ${_U}/mach/mach_host.defs
    ${UROS_UAPI_DIR}/mach/clock.defs
    ${_U}/mach/bootstrap.defs
    ${_U}/mach/exc.defs
    ${UROS_UAPI_DIR}/mach/notify.defs
    # sync.defs: semaphore_create/signal/wait.  The kernel has served these on
    # this target all along -- sync_server.c is generated for mach_kernel -- but
    # no user stub existed, so nothing on x86-64 could call one.  ipc_bench is
    # what asked (#552); the kernel half was never the missing piece.
    ${_U}/mach/sync.defs
    # device.defs used to be held out of this list: its stubs failed their own
    # _Static_asserts at -m64, because the two .defs trees described
    # security_token_t differently and were four bytes apart here.  #470 fixed
    # that in mach_types.defs -- `struct[2] of', which says what the C type is
    # -- and this is the line that makes the repair reachable from a clean
    # tree.  ⚠️ It was missing while the commit that closed #470 said device
    # generated: what generated was a HAND RUN of migcom whose output stayed in
    # the build directory, so printf.c compiled against a header no rule
    # produced and the stubs it calls were in no archive.
    ${UROS_UAPI_DIR}/device/device.defs
    # mach_klog.defs: bootstrap's log_forwarder includes <mach/mach_klog.h>.
    ${_U}/mach/mach_klog.defs
    # mach_debug.defs: bootstrap's elf.c calls host_load_symbol_table.
    #
    # 🔥 This line was held out with a comment saying migcom had a defect on
    # this target, and that was WRONG -- migcom was right and the .defs lied.
    # Its stubs failed two of their own assertions:
    #
    #   "MIG measures the out-of-line info in the wrong unit"
    #   "MIG and the compiler disagree on the size of region"
    #
    # Both name a type whose size follows the pointer width, declared in
    # mach_debug_types.defs as a fixed count of 32-bit words: vm_info_region_t
    # is 40 bytes on i386 and 56 here, vm_info_object_t 84 and 120.  Four more
    # beside them were equally wrong.  Same class as #470, in another file, and
    # the assertion machinery of #416 doing exactly the job it was added for --
    # naming the wrong number rather than sending it.
    ${_U}/mach_debug/mach_debug.defs
  )
  # #931: the user halves only.  A server half calls routines its server
  # writes, so the program that answers an interface generates that half in
  # its own build (add_mig_userland_server): seven of these eleven halves were
  # interfaces only the kernel serves, linked against their own user stubs,
  # and the other four were taken by programs that could make their own.
  set(LIBMACH_MIG_GENERATED)
  foreach(d IN LISTS _DEFS)
    add_mig_userland_client(${d} ${_MIG_OUT} LIBMACH_MIG)
  endforeach()

  # #169: published under the names consumers actually include.
  set(_PUB "${CMAKE_BINARY_DIR}/generated/include/mach")
  file(MAKE_DIRECTORY "${_PUB}")
  # ⚠️ i386 publishes eighteen of these and this published nine, which is not a
  # judgement about what the target needs -- it is the list that happened to be
  # written when only libmach itself consumed them.  bootstrap wanted mach_klog.
  # #931: and no server header -- a server generates its half, header included,
  # in its own build.
  set(_PUB_MAP  mach_interface.h mach_interface.h  mach_port.h mach_port.h
                mach_host.h mach_host.h  clock.h clock.h
                bootstrap.h bootstrap.h  exc.h exc_user.h
                mach_klog.h mach_klog.h
                sync.h sync.h)
  # device/device.h goes under its own directory, which is how it is spelled.
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/include/device")
  set(_PUB_HDRS)
  list(LENGTH _PUB_MAP _n_map)
  math(EXPR _last "${_n_map} - 1")
  foreach(_i RANGE 0 ${_last} 2)
    math(EXPR _j "${_i} + 1")
    list(GET _PUB_MAP ${_i} _from)
    list(GET _PUB_MAP ${_j} _to)
    add_custom_command(OUTPUT ${_PUB}/${_to}
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              ${_MIG_OUT}/${_from} ${_PUB}/${_to}
      DEPENDS ${_MIG_OUT}/${_from}
      COMMENT "Publish mach/${_to} (from ${_from})" VERBATIM)
    list(APPEND _PUB_HDRS ${_PUB}/${_to})
  endforeach()
  add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/include/device/device.h
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${_MIG_OUT}/device.h ${CMAKE_BINARY_DIR}/generated/include/device/device.h
    DEPENDS ${_MIG_OUT}/device.h
    COMMENT "Publish device/device.h" VERBATIM)
  list(APPEND _PUB_HDRS ${CMAKE_BINARY_DIR}/generated/include/device/device.h)

  # #481: and mach_debug/mach_debug.h, which bootstrap.h includes.  What used
  # to answer that spelling was a checked-in copy of this same stub.
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/include/mach_debug")
  add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/include/mach_debug/mach_debug.h
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${_MIG_OUT}/mach_debug.h
            ${CMAKE_BINARY_DIR}/generated/include/mach_debug/mach_debug.h
    DEPENDS ${_MIG_OUT}/mach_debug.h
    COMMENT "Publish mach_debug/mach_debug.h" VERBATIM)
  list(APPEND _PUB_HDRS ${CMAKE_BINARY_DIR}/generated/include/mach_debug/mach_debug.h)

  # ⚠️ The SAME NAME the i386 half uses, and that is the whole point.  It was
  # mig_mach_headers_x86_64, so every consumer had to know which target it was
  # built for -- and 41 CMakeLists in this tree name mig_mach_public_headers.
  # Making each of them choose would have been forty-one copies of a
  # conditional; one name for one role is correct by construction, and only one
  # of the two halves is ever configured.
  add_custom_target(mig_mach_public_headers DEPENDS ${_PUB_HDRS})

  # And the device header under the name its consumers already use.  ⚠️ Same
  # argument: libblk and libsa_fs depend on `mig_device_header', which the i386
  # tree defines beside its own device.defs rule.  Publishing the identical
  # header under a different target name would make every consumer choose.
  add_custom_target(mig_device_header
    DEPENDS ${CMAKE_BINARY_DIR}/generated/include/device/device.h)

  # ── The library itself ───────────────────────────────────────────────
  #
  # Every one of libmach's C sources compiles for this target except strtod.c,
  # which i386 does not build either.
  #
  # crt0.c and stack_protector.c came in with #426: both carried a machine's
  # assembly inside C, and both now carry two.  They are written twice rather
  # than parameterised because the sequences differ in kind and not in width
  # -- the entry argument travels on the stack on one and in a register on the
  # other -- and because a `%esp' that means half a register is the sort of
  # thing an assembler should refuse rather than a macro should paper over.
  #
  # printf.c is in, and with it the reason it was ever out: it reaches the
  # console through <device/device.h>, and crt0 pulls exit, which pulls panic,
  # which calls printf -- so until device.defs generated here, no program on
  # this target could be entered through __start_mach at all.
  #
  # ⚠️ Compiling printf.c is only half of that.  It CALLS device_open and
  # device_write_inband, which live in the stubs device.defs generates, and an
  # archive that holds the caller and not the callee links for exactly as long
  # as nobody calls printf.  The two arrive together above or neither is worth
  # anything.
  file(GLOB _MACH_C CONFIGURE_DEPENDS "*.c")
  file(GLOB _MS_WRAPPERS CONFIGURE_DEPENDS "ms_*.c")
  list(REMOVE_ITEM _MACH_C ${_MS_WRAPPERS})
  list(REMOVE_ITEM _MACH_C
    ${CMAKE_CURRENT_SOURCE_DIR}/strtod.c)           # needs float.h macros

  # bzero, which is memset.c compiled a SECOND time (#552).
  #
  # 🔑 i386 gets both from i386/memset.s -- one SSE2 file providing memset and
  # bzero.  There is no such assembly here, and memset.c yields whichever of the
  # two its -DBZERO switch selects, so a single compilation leaves bzero
  # undefined.  ipc_bench's mem_bench is what noticed: it times bzero AS
  # DISTINCT from memset, which is the reason not to quietly point one at the
  # other -- a benchmark whose subject has been substituted measures the
  # substitute.
  #
  # An OBJECT library rather than a copied source file: two compilations of one
  # file cannot live in one target, and a second copy of the code would be a
  # second thing to keep in step.
  add_library(libmach_bzero OBJECT ${CMAKE_CURRENT_SOURCE_DIR}/memset.c)
  target_compile_definitions(libmach_bzero PRIVATE BZERO)
  target_compile_options(libmach_bzero PRIVATE ${UROS_ARCH_FLAGS}
    $<$<COMPILE_LANGUAGE:C>:-std=gnu11 -D_BSD -fno-builtin
                            -mstack-protector-guard=global -include stdint.h>)

  add_library(libmach STATIC ${_traps_pp} ${_MACH_C} ${LIBMACH_MIG_GENERATED}
                             $<TARGET_OBJECTS:libmach_bzero>)
  add_dependencies(libmach mig_mach_public_headers)
  set_target_properties(libmach PROPERTIES
    OUTPUT_NAME "mach"
    ARCHIVE_OUTPUT_DIRECTORY
      "${CMAKE_BINARY_DIR}/export/uros/${UROS_TARGET_ARCH}/user/lib")

  target_compile_options(libmach PRIVATE ${UROS_ARCH_FLAGS})
  # ⚠️ -mstack-protector-guard=global, and the i386 half below has always had
  # it.  Without it gcc reads the canary from %fs:0x28 -- the TLS slot, which
  # is the sane default on a system whose libc installs a TCB before any
  # protected function runs.  Here nothing does: this library IS the startup,
  # FS base is zero when mach_init is called, and the first canary prologue
  # reads address 0x28 and takes a page fault at the second instruction of the
  # first function crt0 calls.
  #
  # 🔥 stack_protector.c defines __stack_chk_guard and crt0 calls
  # init_stack_guard() to fill it -- a global canary, written on every startup
  # and read by nothing, because the compiler was emitting the other kind.
  # The two halves were consistent with each other and with nothing in
  # between; on i386 the flag is what joined them, and it was never copied.
  target_compile_options(libmach PRIVATE
    $<$<COMPILE_LANGUAGE:C>:-std=gnu11 -D_BSD -fno-builtin 
                            -mstack-protector-guard=global -include stdint.h>)


  # The MIG OUTPUT directory is not here, and does not need to be: the
  # generated stubs include their own headers with quotes, and a quoted
  # include looks in the including file's own directory first.  What is
  # published from there is published by name, under generated/include/mach.
  target_include_directories(libmach PUBLIC
    ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/uapi
    ${CMAKE_BINARY_DIR}/generated/include
    ${CMAKE_SOURCE_DIR}/src/mach_services/include
    ${UROS_ARCH_INCLUDE}
    ${CMAKE_SOURCE_DIR}/src/mach_kernel
    ${CMAKE_SOURCE_DIR}/include)

  # #931: user halves only, checked each time the archive is made.  Here and
  # not in the half below: i386's libmach is generated by its own path and
  # keeps its server halves.
  uros_add_mig_server_half_check(libmach)

  # The musl half (#414), from the list the target above is built from, and
  # with no bzero object: that one exists for a libmach with no assembly, and
  # musl has its own.
  uros_add_libmach_core("${_traps_pp};${_MACH_C};${LIBMACH_MIG_GENERATED}")

  uros_libmach_refuse_duplicates()
  return()
endif()

# Collect the local sources (only .c and .S; lowercase .s needs preprocessing)
file(GLOB LIB_SOURCES CONFIGURE_DEPENDS "*.c" "*.S")
file(GLOB TOP_S_LOWER_S CONFIGURE_DEPENDS "*.s")

# Exclude ms_*.c wrappers: they call mig_<name>() variants that require a sed-based
# post-processing rename of MIG output (the original common.mk did this).  Without
# the rename, the MIG stubs provide the public names (vm_allocate, etc.) directly,
# which is sufficient for the bootstrap server and standalone Mach programs.
file(GLOB MS_WRAPPERS CONFIGURE_DEPENDS "ms_*.c")
list(REMOVE_ITEM LIB_SOURCES ${MS_WRAPPERS})

# Exclude C implementations replaced by SSE2 assembly in i386/ (#106 import
# from libsa_mach).
list(FILTER LIB_SOURCES EXCLUDE REGEX "(bcopy|memcpy|memmove|memset)\\.c$")

# sprintf.c (imported from libsa_mach) provides sprintf/vsprintf/snprintf/
# vsnprintf.  printf.c (also from libsa_mach) used to also define sprintf/
# vsprintf — now stripped from printf.c after #106 since the duplicates
# collided once --allow-multiple-definition was removed.

# strtod.c needs float.h macros (DBL_DIG, HUGE_VAL, ...) that our local
# sa_mach/i386/float.h does not provide.  No userspace target calls strtod
# today, so excluding it costs nothing.  Re-enable when the float.h gap is
# closed (or when musl lands and replaces this file wholesale).
list(REMOVE_ITEM LIB_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/strtod.c)

# Per-file: strtod.c needs math.h (frexp, ldexp, modf, ...) — imported from
# libsa_mach in #106.  Other files only need stdint.h.

# __NO_UNDERSCORES__: ELF does not prefix symbols with '_' (unlike Mach-O/a.out)
# ⚠️ uapi is on this line because mach_traps.s is `#include <mach/syscall_sw.h>'
# and nothing else -- the trap table, which #481 moved there from export/include.
set(ASM_PREPROCESS_INCLUDES "-D__NO_UNDERSCORES__ -I${CMAKE_CURRENT_SOURCE_DIR} -I${CMAKE_BINARY_DIR}/generated/include -I${CMAKE_SOURCE_DIR}/src/mach_services/include -I${UROS_UAPI_DIR} -I${UROS_ARCH_INCLUDE} -I${CMAKE_SOURCE_DIR}/src/mach_kernel -I${CMAKE_SOURCE_DIR}/include")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/asm")

# Preprocess ALL lowercase .s files (they use #include and need CPP)
foreach(sfile IN LISTS TOP_S_LOWER_S)
  get_filename_component(sname ${sfile} NAME)
  set(pp_output "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/${sname}.S")
  add_custom_command(
    OUTPUT ${pp_output}
    COMMAND /bin/sh -c "${CMAKE_C_COMPILER} -E -x assembler-with-cpp -D__ASSEMBLER__ ${ASM_PREPROCESS_INCLUDES} ${sfile} | sed -e 's#/ # #g' -e 's/\\.align ALIGN/.align 2/g' -e 's/^ \\+zero /# zero /g' > ${pp_output}"
    DEPENDS ${sfile}
            ${UROS_UAPI_DIR}/mach/syscall_sw.h
    COMMENT "Preprocessing asm ${sfile}"
    VERBATIM
  )
  set_source_files_properties(${pp_output} PROPERTIES GENERATED TRUE)
  list(APPEND LIB_SOURCES ${pp_output})
endforeach()

# Add the i386-specific sources, if present
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/i386")
  file(GLOB ARCH_SOURCES CONFIGURE_DEPENDS "i386/*.c" "i386/*.S")
  file(GLOB ARCH_S_LOWER_S CONFIGURE_DEPENDS "i386/*.s")
  # bzero.s is the legacy non-SSE bzero — memset.s (imported from libsa_mach
  # in #106) provides both memset AND bzero with SSE2.  Drop the duplicate.
  list(FILTER ARCH_S_LOWER_S EXCLUDE REGEX "/bzero\\.s$")
  list(APPEND LIB_SOURCES ${ARCH_SOURCES})

  # 64-bit divisions, and ONE copy only (#415).
  #
  # i386 has no instruction that divides a 64-bit value, so the compiler
  # emits a call to a helper; libmach is linked -nostdlib and does not get
  # it from the compiler's runtime.  It is needed here for the same reason
  # the kernel needs it: doprnt.c prints a `long long' since #415 taught it
  # the length modifier it used to discard.
  #
  # 🔑 The KERNEL'S FILE is compiled instead of copied.  The formatter in
  # this tree already exists in two copies (kern/printf.c and libmach/doprnt.c),
  # and that is a divergence you can see by reading; two copies of a long
  # division would diverge silently and produce plausible digits -- which is
  # the worst possible failure for something whose only job is to report
  # other failures.
  #
  # ⚠️ It is not kernel code: it is a property of the ARCHITECTURE, and it
  # lives in i386/ because that is the only place for arch code this tree has.
  list(APPEND LIB_SOURCES
    ${CMAKE_SOURCE_DIR}/src/mach_kernel/i386/divide64.c)
  foreach(sfile IN LISTS ARCH_S_LOWER_S)
    get_filename_component(sname ${sfile} NAME)
    set(pp_output "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/${sname}.S")
    add_custom_command(
      OUTPUT ${pp_output}
      COMMAND /bin/sh -c "${CMAKE_C_COMPILER} -E -x assembler-with-cpp -D__ASSEMBLER__ ${ASM_PREPROCESS_INCLUDES} ${sfile} | sed -e 's#/ # #g' -e 's/\\.align ALIGN/.align 2/g' -e 's/^ \\+zero /# zero /g' > ${pp_output}"
      DEPENDS ${sfile}
      COMMENT "Preprocessing asm ${sfile}"
      VERBATIM
    )
    set_source_files_properties(${pp_output} PROPERTIES GENERATED TRUE)
    list(APPEND LIB_SOURCES ${pp_output})
  endforeach()
endif()

# Generate MIG user stubs from kernel .defs BEFORE creating the library target
# (add_library snapshots the source list; appending afterwards has no effect)
#
# Explicit list matching the original common.mk MIG_DEFS (17 .defs files).
# Do NOT glob — the kernel tree contains extra .defs (prof.defs, etc.) that
# either fail MIG parsing or are not used by userspace.

set(_KERNEL ${CMAKE_SOURCE_DIR}/src/mach_kernel)
set(_UAPI   ${UROS_UAPI_DIR})
# MIG include path: export tree first (userspace .defs), then kernel for extras
set(_MIG_INC ${_UAPI} ${UROS_ARCH_INCLUDE} ${_KERNEL} ${_UAPI}/mach_debug)

# --- All .defs userland needs (matching original common.mk MIG_DEFS) ---
# ⚠️ This list used to say it took the export tree on purpose, because "the
# kernel tree's .defs have kernel-internal definitions (alarm_port_t, SEQNOS
# conditionals, etc.) that produce incompatible MIG output for userspace".
# The two are one file now (#471), and the claim did not survive being
# tested: alarm_port_t carries an `#else ctype: mach_port_t' that hands
# userland exactly what the export copy handed it, and the SEQNOS difference
# was `#endif SEQNOS' against `#endif' -- trailing tokens on a directive, not
# a branch.  What settles it is that the generated stubs did not move.
set(EXPORT_MIG_DEFS
  ${_UAPI}/mach/bootstrap.defs
  ${UROS_UAPI_DIR}/mach/clock.defs
  ${_UAPI}/mach/clock_reply.defs
  ${UROS_UAPI_DIR}/mach/default_pager_object.defs
  ${_UAPI}/mach/exc.defs
  ${_UAPI}/mach/ledger.defs
  ${_UAPI}/mach/mach.defs
  ${_UAPI}/mach/mach_host.defs
  ${_UAPI}/mach/mach_klog.defs
  ${UROS_UAPI_DIR}/mach/mach_norma.defs
  ${_UAPI}/mach/mach_port.defs
  ${_UAPI}/mach/memory_object.defs
  ${_UAPI}/mach/memory_object_default.defs
  ${UROS_UAPI_DIR}/mach/notify.defs
  ${_UAPI}/mach/sync.defs
  ${_UAPI}/mach_debug/mach_debug.defs
  ${_UAPI}/device/device_request.defs
  ${_UAPI}/device/device_reply.defs
)
foreach(DEFS IN LISTS EXPORT_MIG_DEFS)
  add_mig_defs(${DEFS} ${_MIG_INC})
  get_filename_component(DEFS_NAME ${DEFS} NAME_WE)
  list(APPEND LIB_SOURCES ${${DEFS_NAME}_MIG_GENERATED})
endforeach()

# --- #169: publish MIG-generated user/server headers as <mach/NAME.h> --------
# Single source of truth: .defs files generate headers into build/generated/
# (done above by add_mig_defs).  Here we copy them into the public include
# path build/generated/include/mach/ so every userspace target that has
# generated/include in its include search path can resolve <mach/bootstrap.h>
# etc. from the regenerated copy instead of a checked-in stale one.
#
# Rows: <build-generated filename>  <public filename under mach/>
# One rename preserves a legacy public name to avoid a source-wide rename:
#   memory_object_default_user.h -> memory_object_default.h
set(_PUB_MACH_DIR "${CMAKE_BINARY_DIR}/generated/include/mach")
file(MAKE_DIRECTORY "${_PUB_MACH_DIR}")

set(_MIG_PUBLIC_MAP
  # Build filename from add_mig_defs is <defs>.h / <defs>_server.h.
  # Public filename is the legacy name consumers actually #include.
  # user-mode
  bootstrap.h                    bootstrap.h
  clock.h                        clock.h
  clock_reply.h                  clock_reply.h
  default_pager_object.h         default_pager_object.h
  exc.h                          exc_user.h
  ledger.h                       ledger.h
  mach_host.h                    mach_host.h
  mach_klog.h                    mach_klog.h
  mach_interface.h               mach_interface.h
  mach_norma.h                   mach_norma.h
  mach_port.h                    mach_port.h
  memory_object_default.h        memory_object_default.h
  sync.h                         sync.h
  # server-mode
  bootstrap_server.h             bootstrap_server.h
  exc_server.h                   exc_server.h
  memory_object_default_server.h memory_object_default_server.h
  memory_object_server.h         memory_object_server.h
  notify_server.h                notify_server.h
)

set(_MIG_PUBLIC_HEADERS)
list(LENGTH _MIG_PUBLIC_MAP _map_len)
math(EXPR _map_last "${_map_len} - 1")
foreach(_i RANGE 0 ${_map_last} 2)
  math(EXPR _j "${_i} + 1")
  list(GET _MIG_PUBLIC_MAP ${_i} _src_name)
  list(GET _MIG_PUBLIC_MAP ${_j} _dst_name)
  set(_src "${CMAKE_BINARY_DIR}/generated/${_src_name}")
  set(_dst "${_PUB_MACH_DIR}/${_dst_name}")
  add_custom_command(
    OUTPUT ${_dst}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_src} ${_dst}
    DEPENDS ${_src}
    COMMENT "Publish mach/${_dst_name} (from ${_src_name})"
    VERBATIM
  )
  list(APPEND _MIG_PUBLIC_HEADERS ${_dst})
endforeach()

# #481: the three that are published outside mach/.  Each of these spellings
# used to be answered by a checked-in copy of the very stub generated here --
# _mach_debug_user_, _device_reply_user_, _device_request_user_ -- so an edit
# to the .defs reached the stub and not the header its callers included.
# Rows: <subdirectory under generated/include>  <generated name>
set(_MIG_PUBLIC_SUBDIR_MAP
  mach_debug  mach_debug.h
  device      device_reply.h
  device      device_request.h
)
list(LENGTH _MIG_PUBLIC_SUBDIR_MAP _sub_len)
math(EXPR _sub_last "${_sub_len} - 1")
foreach(_i RANGE 0 ${_sub_last} 2)
  math(EXPR _j "${_i} + 1")
  list(GET _MIG_PUBLIC_SUBDIR_MAP ${_i} _sub)
  list(GET _MIG_PUBLIC_SUBDIR_MAP ${_j} _name)
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/include/${_sub}")
  add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/generated/include/${_sub}/${_name}
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_BINARY_DIR}/generated/${_name}
            ${CMAKE_BINARY_DIR}/generated/include/${_sub}/${_name}
    DEPENDS ${CMAKE_BINARY_DIR}/generated/${_name}
    COMMENT "Publish ${_sub}/${_name}"
    VERBATIM
  )
  list(APPEND _MIG_PUBLIC_HEADERS ${CMAKE_BINARY_DIR}/generated/include/${_sub}/${_name})
endforeach()

add_custom_target(mig_mach_public_headers DEPENDS ${_MIG_PUBLIC_HEADERS})

# device.defs: the parent CMakeLists already generates device_user.c / device_server.c
# (and the public device/device.h header) via a standalone custom command, so we
# just reference those outputs here to avoid duplicate-rule errors.
list(APPEND LIB_SOURCES
  ${CMAKE_BINARY_DIR}/generated/device_user.c
  ${CMAKE_BINARY_DIR}/generated/device_server.c
)
set_source_files_properties(
  ${CMAKE_BINARY_DIR}/generated/device_user.c
  ${CMAKE_BINARY_DIR}/generated/device_server.c
  PROPERTIES GENERATED TRUE
)

add_library(libmach STATIC ${LIB_SOURCES})

# #469: which trap mach_msg() reaches the kernel through.  OFF is the narrow
# six-argument urmach_msg; ON restores the nine-argument overwrite form
# verbatim, so that the two can be built and measured against each other.
#
# ⚠️ On mach_msg.c ONLY.  A definition applied to the whole library would
# rebuild eighty objects between the A and the B of a measurement, and the
# difference would no longer be one function.
option(UROS_MACH_MSG_WIDE "mach_msg() uses the nine-argument trap (#469)" OFF)
set_source_files_properties(mach_msg.c PROPERTIES COMPILE_DEFINITIONS
  "$<$<BOOL:${UROS_MACH_MSG_WIDE}>:UROS_MACH_MSG_WIDE>")

# Depend on MIG-generated device/device.h (defined in parent CMakeLists)
add_dependencies(libmach mig_device_header mig_mach_public_headers)

# Compat: the code is historical (K&R/gnu89); we set less strict options to compile
# Apply C-only options (including -include stdint.h) only when compiling C sources
target_compile_options(libmach PRIVATE $<$<COMPILE_LANGUAGE:C>:-std=gnu11 -D_BSD -fno-builtin  -mstack-protector-guard=global -include stdint.h>)

# Build assembly files and C as 32-bit where needed
target_compile_options(libmach PRIVATE ${UROS_ARCH_FLAGS} -msse -msse2)
target_compile_options(libmach PRIVATE ${UROS_ARCH_FLAGS})

# Work around GCC constprop + SSP + va_list code generation bug on i386:
# GCC creates a constprop clone of _doprnt where the va_list calling
# convention is inconsistent between the inlined printf and standalone
# vprintf callers.  Disable SSP for printf.c until GCC is fixed.
# (Imported from libsa_mach via #106.)
set_source_files_properties(printf.c PROPERTIES COMPILE_FLAGS -fno-stack-protector)

# Mach userspace headers (sa_mach) only for this library
target_include_directories(libmach BEFORE PUBLIC
  ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
)
target_include_directories(libmach PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/uapi			# #179 — UAPI split
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/include
)

# The archives go in export/<system>/lib, for compatibility with the existing tree
set_target_properties(libmach PROPERTIES
  OUTPUT_NAME "mach"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/lib"
)

# The musl half of this library, from the same list as the target above (#251).
uros_add_libmach_core("${LIB_SOURCES}")

# #1041: the same check for i386's libmach, defined above.
uros_libmach_refuse_duplicates()
