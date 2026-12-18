# libposix-uros — POSIX personality shim sitting under musl libc (#250).
#
# Built when -DUROS_BUILD_MUSL=ON.  Produces a static archive that the
# smoke test (and, from Phase 3 onward, every migrated server) links
# alongside libc-musl.a.

if(NOT UROS_BUILD_MUSL)
  return()
endif()

cmake_minimum_required(VERSION 3.16)
project(libposix-uros C ASM)

# -----------------------------------------------------------------------
# Phase 4 (#252): the signals client lives in this library and talks to
# proc_server via MIG.  Generate proc_user.c locally so every musl-
# linked server picks up the stubs by transitively linking us — they
# do not need their own MIG rule.
# -----------------------------------------------------------------------
set(MIG_SCRIPT ${CMAKE_SOURCE_DIR}/../scripts/mig)
set(PROC_DEFS   ${CMAKE_SOURCE_DIR}/src/servers/proc_server/proc.defs)
set(PROC_USER_C ${CMAKE_CURRENT_BINARY_DIR}/proc_user.c)
set(PROC_USER_H ${CMAKE_CURRENT_BINARY_DIR}/proc.h)

add_custom_command(
  OUTPUT ${PROC_USER_C} ${PROC_USER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${CMAKE_BINARY_DIR}/generated/include
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -I${CMAKE_SOURCE_DIR}/src/servers/proc_server
    -header ${PROC_USER_H}
    -sheader /dev/null
    -user ${PROC_USER_C}
    -server /dev/null
    ${PROC_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${PROC_DEFS}
  COMMENT "MIG: proc.defs (libposix-uros)"
  VERBATIM
)
set_source_files_properties(${PROC_USER_C} ${PROC_USER_H} PROPERTIES GENERATED TRUE)

# #904: pipe_server's client stubs, for posix_pipe.c: the registration of a
# pipe, and its tokens, whose deaths pipe_server reads as an end gone.
set(PIPE_DEFS   ${CMAKE_SOURCE_DIR}/src/servers/pipe_server/pipe.defs)
set(PIPE_USER_C ${CMAKE_CURRENT_BINARY_DIR}/pipe_user.c)
set(PIPE_USER_H ${CMAKE_CURRENT_BINARY_DIR}/pipe.h)

add_custom_command(
  OUTPUT ${PIPE_USER_C} ${PIPE_USER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${CMAKE_BINARY_DIR}/generated/include
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -I${CMAKE_SOURCE_DIR}/src/servers/pipe_server
    -header ${PIPE_USER_H}
    -sheader /dev/null
    -user ${PIPE_USER_C}
    -server /dev/null
    ${PIPE_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${PIPE_DEFS}
  COMMENT "MIG: pipe.defs (libposix-uros)"
  VERBATIM
)
set_source_files_properties(${PIPE_USER_C} ${PIPE_USER_H} PROPERTIES GENERATED TRUE)

# #931: the server half of exc.defs, for exceptions.c -- the demultiplexer and
# the three catch_ routines it calls, which exceptions.c writes.  It used to
# come from libmach_core, which keeps user halves only now: a server half calls
# routines its server writes, and in a program of musl the server of its
# exceptions is this library.
set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    )
set(PU_EXC_GENERATED)
add_mig_userland_server(${UROS_UAPI_DIR}/mach/exc.defs
                        ${CMAKE_CURRENT_BINARY_DIR}/mig PU_EXC)
# Measured, as for the stubs below: under this library's -Wall -Wextra the
# server half emits exactly two classes, three times each, both from migcom's
# template and neither a defect -- the routine table keeps each catch_ routine
# as a kern_return_t (*)(void) it never calls through (the demultiplexer calls
# the _X stub, which calls the routine with its own type), and leaves each
# descriptor's last field, max_reply_msg, to its zero.  libmach compiled the
# same file without -Wextra and never saw them.
set_source_files_properties(${PU_EXC_GENERATED} PROPERTIES
  COMPILE_OPTIONS "-Wno-cast-function-type;-Wno-missing-field-initializers"
)

# Phase 5 (#254): exec_server client stubs.  Same pattern as proc.defs
# above — generated locally, linked into libposix-uros, so any musl-
# linked server gets execve() routing through us.
set(EXEC_DEFS   ${CMAKE_SOURCE_DIR}/src/servers/exec_server/exec.defs)
set(EXEC_USER_C ${CMAKE_CURRENT_BINARY_DIR}/exec_user.c)
set(EXEC_USER_H ${CMAKE_CURRENT_BINARY_DIR}/exec.h)

add_custom_command(
  OUTPUT ${EXEC_USER_C} ${EXEC_USER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${CMAKE_BINARY_DIR}/generated/include
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -I${CMAKE_SOURCE_DIR}/src/servers/exec_server
    -header ${EXEC_USER_H}
    -sheader /dev/null
    -user ${EXEC_USER_C}
    -server /dev/null
    ${EXEC_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${EXEC_DEFS}
  COMMENT "MIG: exec.defs (libposix-uros)"
  VERBATIM
)
set_source_files_properties(${EXEC_USER_C} ${EXEC_USER_H} PROPERTIES GENERATED TRUE)

# #275.4-bis: char_server.defs user stubs for /dev/tty open + tty fd
# routing.  Same pattern as proc.defs / exec.defs above.
set(CHAR_DEFS   ${CMAKE_SOURCE_DIR}/src/servers/char_server/char_server.defs)
set(CHAR_USER_C ${CMAKE_CURRENT_BINARY_DIR}/char_server_user.c)
set(CHAR_USER_H ${CMAKE_CURRENT_BINARY_DIR}/char_server.h)

add_custom_command(
  OUTPUT ${CHAR_USER_C} ${CHAR_USER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${CMAKE_BINARY_DIR}/generated/include
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -I${CMAKE_SOURCE_DIR}/src/servers/char_server
    -header ${CHAR_USER_H}
    -sheader /dev/null
    -user ${CHAR_USER_C}
    -server /dev/null
    ${CHAR_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${CHAR_DEFS}
  COMMENT "MIG: char_server.defs (libposix-uros)"
  VERBATIM
)
set_source_files_properties(${CHAR_USER_C} ${CHAR_USER_H} PROPERTIES GENERATED TRUE)

# Phase 6a (#256): i386_set_ldt MIG stubs.  The user side isn't
# generated anywhere else in the tree (mach_i386.defs only emits the
# in-kernel server impl by default), so we MIG it locally.  i386's alone:
# x86-64 has no LDT to set, and a thread's FS base goes through a trap or
# through thread_set_state (#414).
if(UROS_TARGET_ARCH STREQUAL "i386")
set(MACH_I386_DEFS   ${CMAKE_SOURCE_DIR}/src/mach_kernel/mach/i386/mach_i386.defs)
set(MACH_I386_USER_C ${CMAKE_CURRENT_BINARY_DIR}/mach_i386_user.c)
set(MACH_I386_USER_H ${CMAKE_CURRENT_BINARY_DIR}/mach_i386.h)

add_custom_command(
  OUTPUT ${MACH_I386_USER_C} ${MACH_I386_USER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${CMAKE_BINARY_DIR}/generated/include
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel/mach/i386
    -header ${MACH_I386_USER_H}
    -sheader /dev/null
    -user ${MACH_I386_USER_C}
    -server /dev/null
    ${MACH_I386_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${MACH_I386_DEFS}
  COMMENT "MIG: mach_i386.defs (libposix-uros)"
  VERBATIM
)
set_source_files_properties(${MACH_I386_USER_C} ${MACH_I386_USER_H} PROPERTIES GENERATED TRUE)
endif()

set(LIBPOSIX_UROS_SRCS
  syscall.c
  handlers.c
  posix_fd.c
  posix_pipe.c
  posix_time.c
  posix_exec_fds.c
  uros_start.c
  stubs.c
  libmach_musl.c
  signals.c
  exceptions.c
  posix_exec.c
  posix_spawn.c
  posix_wait.c
  posix_fork.c
  posix_clone.c
  posix_futex.c
  ${PROC_USER_C}
  ${EXEC_USER_C}
  ${CHAR_USER_C}
  ${PIPE_USER_C}
  ${PU_EXC_GENERATED}
  ${UROS_TARGET_ARCH}/posix_tls.c
  ${UROS_TARGET_ARCH}/fork_capture.S
  ${UROS_TARGET_ARCH}/clone_trampoline.S
)
if(UROS_TARGET_ARCH STREQUAL "i386")
  list(APPEND LIBPOSIX_UROS_SRCS ${MACH_I386_USER_C})
else()
  list(APPEND LIBPOSIX_UROS_SRCS x86_64/unmap_and_exit.S)
endif()

add_library(libposix-uros STATIC ${LIBPOSIX_UROS_SRCS})

add_dependencies(libposix-uros mig_mach_public_headers)

target_compile_options(libposix-uros PRIVATE
  ${UROS_ARCH_FLAGS} $<$<COMPILE_LANGUAGE:C>:-std=gnu11 -fno-builtin
                          -ffreestanding -fno-stack-protector
                          -Wall -Wextra -Werror>
  ${UROS_ARCH_FLAGS}
)

# Phase 6b smoke (#257): the same -DUROS_PTHREAD_SMOKE=1 the user passes
# via CMAKE_C_FLAGS for the C side must also reach our trampoline asm.
# CMake doesn't forward CMAKE_C_FLAGS to ASM compilation, so we mirror
# the flag onto the ASM build line for this target only.
if(CMAKE_C_FLAGS MATCHES "UROS_PTHREAD_SMOKE")
  target_compile_options(libposix-uros PRIVATE
    $<$<COMPILE_LANGUAGE:ASM>:-DUROS_PTHREAD_SMOKE=1>)
endif()

# Narrow the diagnostics on the MIG-generated stubs to the two classes migcom
# actually emits, instead of turning them all off.
#
# ⚠️ It was `-w', which hides every class forever -- including one that appears
# for the first time tomorrow in a stub nobody reread.  A guard that is always
# true is worse than none.  Measured rather than guessed: with the flag off,
# these four files produce exactly
#
#   suggest parentheses around `+' in operand of `&'   [-Wparentheses]
#   unused variable `_MIG_Ignore_Count_' / `_devicesTemp_' [-Wunused-variable]
#
# plus, in mach_i386_user.c, a third that is NOT cosmetic:
#
#   dereferencing type-punned pointer will break strict-aliasing rules
#
# from migcom's copy-in idiom `*(char **)&desc_list = _desc_listTemp_;'.  That
# one is answered with -fno-strict-aliasing rather than -Wno-: at -O2 the
# compiler is entitled to reorder that store past the RPC that reads the
# variable, so silencing the message would leave the miscompilation and remove
# the notice.  The flag makes the code mean what it is written to mean.
#
# All three come out of migcom's templates and cannot be fixed by editing
# a generated file.  The generator is where they belong, and #493 is where
# that is written down -- including the two classes in OTHER generated stubs
# that are not merely cosmetic.
set_source_files_properties(${PROC_USER_C} PROPERTIES
  COMPILE_OPTIONS "-Wno-parentheses;-Wno-unused-variable;-fno-strict-aliasing"
)
set_source_files_properties(${EXEC_USER_C} PROPERTIES
  COMPILE_OPTIONS "-Wno-parentheses;-Wno-unused-variable;-fno-strict-aliasing"
)
set_source_files_properties(${CHAR_USER_C} PROPERTIES
  COMPILE_OPTIONS "-Wno-parentheses;-Wno-unused-variable;-fno-strict-aliasing"
)
if(UROS_TARGET_ARCH STREQUAL "i386")
  set_source_files_properties(${MACH_I386_USER_C} PROPERTIES
    COMPILE_OPTIONS "-Wno-parentheses;-Wno-unused-variable;-fno-strict-aliasing"
  )
endif()

# musl headers (errno.h, signal.h, ...) — published by Phase 1
# ExternalProject under build/src/contrib/musl-install/.
# In-tree proc/Mach headers come via the include paths below.
target_include_directories(libposix-uros PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_BINARY_DIR}/src/contrib/musl-install/include
)

# Internal-only includes for MIG output, kernel/mach RPC headers, etc.
target_include_directories(libposix-uros PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}        # generated proc.h / exec.h
  ${CMAKE_BINARY_DIR}/generated      # generated mach.h / mach_port.h (#276)
  ${CMAKE_BINARY_DIR}/generated/include
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${CMAKE_SOURCE_DIR}/src/servers/proc_server
  ${CMAKE_SOURCE_DIR}/src/servers/exec_server
  ${CMAKE_SOURCE_DIR}/src/servers/char_server
  ${CMAKE_SOURCE_DIR}/src/servers/pipe_server   # pipe_types.h (#904)
  ${CMAKE_SOURCE_DIR}/src/lib/libvfs   # libvfs.h, vfs_types.h (#262)
)

# Ensure musl has been built before we try to compile against its
# headers.
# 🔥 UROS_BUILD_MUSL, not `if(TARGET musl_extproj)' (#434).
#
# This target is created from add_subdirectory(src), which runs BEFORE
# add_subdirectory(src/contrib) -- so when the old guard was evaluated
# musl_extproj did not exist yet, the condition was false, and the
# dependency was never added.  Silently: a guard written to guarantee an
# ordering was the reason there was none.
#
# It is not that add_dependencies() needs the target to exist; a dozen
# other call sites in src/ name musl_extproj with no guard at all and are
# ordered correctly, because CMake resolves the name at generate time.
# The option is known at configure time and does not depend on directory
# order, so it is what the condition asks about.
if(UROS_BUILD_MUSL)
  add_dependencies(libposix-uros musl_extproj)
endif()

set_target_properties(libposix-uros PROPERTIES
  OUTPUT_NAME "posix-uros"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/lib"
)

# ---------------------------------------------------------------------------
# PIC variant for the umbrella libc.so (#234 incr 2b).
#
# Same sources and flags as libposix-uros, compiled position-independent so
# it can be folded into musl's libc.so via EXTRA_OBJS — the dynamic linker
# (== libc.so) thus carries the real __uros_syscall dispatcher + Mach/VFS
# stack.  The static system servers keep using the non-PIC libposix-uros, so
# their proven path is untouched.  Build/include flags are copied from the
# base target so the two never drift.
# ---------------------------------------------------------------------------
# The -pic archive carries an extra TU (dyn_bootstrap.c) that registers
# mach_init() as a constructor — picked up by ld-musl's __init_array
# walker so name_server_port et al. are valid before main() in dynamic
# tasks (#234 incr 4).  Static binaries call mach_init() explicitly and
# do not need it.
add_library(libposix-uros-pic STATIC ${LIBPOSIX_UROS_SRCS} dyn_bootstrap.c)
add_dependencies(libposix-uros-pic mig_mach_public_headers)
if(UROS_BUILD_MUSL)
  add_dependencies(libposix-uros-pic musl_extproj)
endif()
set_target_properties(libposix-uros-pic PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_options(libposix-uros-pic PRIVATE
  $<TARGET_PROPERTY:libposix-uros,COMPILE_OPTIONS>)
target_include_directories(libposix-uros-pic PRIVATE
  $<TARGET_PROPERTY:libposix-uros,INCLUDE_DIRECTORIES>)
set_target_properties(libposix-uros-pic PROPERTIES OUTPUT_NAME "posix-uros-pic")

# #434: <pthread.h> pulls <machine/pthread_impl.h>, which libpthreads
# PUBLISHES into generated/include.  This target uses the header without
# linking the library, so nothing ordered it before the copy and a build
# from an empty directory could compile first and fail.
if(TARGET libposix-uros)
  add_dependencies(libposix-uros pthread_impl_published)
endif()
if(TARGET libposix-uros-pic)
  add_dependencies(libposix-uros-pic pthread_impl_published)
endif()
