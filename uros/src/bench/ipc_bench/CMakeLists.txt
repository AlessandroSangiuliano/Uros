cmake_minimum_required(VERSION 3.16)
project(ipc_bench C)

# ===========================================================================
# MIG-generated ext2fs_server user stubs (for disk I/O benchmark)
# ===========================================================================

set(MIG_SCRIPT ${CMAKE_SOURCE_DIR}/../scripts/mig)
set(EXT2_DEFS ${CMAKE_SOURCE_DIR}/src/servers/ext_server/ext2fs_server.defs)

set(EXT2_USER_C ${CMAKE_CURRENT_BINARY_DIR}/ext2fs_server_user.c)
set(EXT2_USER_H ${CMAKE_CURRENT_BINARY_DIR}/ext2fs_server.h)
set(EXT2_SERVER_C ${CMAKE_CURRENT_BINARY_DIR}/ext2fs_server_server.c)
set(EXT2_SERVER_H ${CMAKE_CURRENT_BINARY_DIR}/ext2fs_server_server.h)

add_custom_command(
  OUTPUT ${EXT2_USER_C} ${EXT2_USER_H} ${EXT2_SERVER_C} ${EXT2_SERVER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -header ${EXT2_USER_H}
    -sheader ${EXT2_SERVER_H}
    -user ${EXT2_USER_C}
    -server ${EXT2_SERVER_C}
    ${EXT2_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${EXT2_DEFS}
  COMMENT "MIG: ext2fs_server.defs (user stubs for ipc_bench)"
  VERBATIM
)

# ===========================================================================
# MIG-generated exec_server user stubs (#228 v0.1.0 smoke test)
# ===========================================================================

set(EXEC_DEFS ${CMAKE_SOURCE_DIR}/src/servers/exec_server/exec.defs)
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
  COMMENT "MIG: exec.defs (user stubs for ipc_bench smoke test)"
  VERBATIM
)

# ===========================================================================
# MIG-generated proc_server user stubs (#237 v0.1.0 smoke test)
# ===========================================================================

set(PROC_DEFS ${CMAKE_SOURCE_DIR}/src/servers/proc_server/proc.defs)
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
  COMMENT "MIG: proc.defs (user stubs for ipc_bench smoke test)"
  VERBATIM
)

# ===========================================================================
# Source files
# ===========================================================================
# #552: the two suites that need libvfs, built on BOTH targets.
#
# 🔴 They were held out of x86-64 on a premise that fell: that migcom summed
# field sizes without alignment padding.  It did not -- rtFindSize had aligned
# every field since #416 -- and what fs_stat's reply lacked was a DECLARED
# alignment (`struct[20] of unsigned32' for an 8-aligned C type); libvfs has
# built here since #553.  Whether each suite can RUN is a question about the
# boot, not the target, so each one asks it at runtime by the presence of the
# servers it needs, and says NOT ASKED when they are not there.
set(VFS_SMOKE_C libvfs_smoke.c proc_smoke.c)
set(VFS_LIB libvfs)


set(IPC_BENCH_SOURCES
  ipc_bench.c
  disk_bench.c
  mem_bench.c
  flipc2_bench.c
  flipc2_bench_common.c
  flipc2_bench_throughput.c
  flipc2_bench_rpc.c
  flipc2_bench_inter.c
  flipc2_bench_game.c
  flipc2_bench_endpoint.c
  flipc2_bench_bufgroup.c
  flipc2_bench_pollset.c
  flipc2_bench_mpsc.c
  exec_smoke.c
  ${VFS_SMOKE_C}
  ${EXT2_USER_C}
  ${EXEC_USER_C}
  ${PROC_USER_C}
)

# ===========================================================================
# Build target: Mach standalone executable (same pattern as default_pager)
# ===========================================================================

add_executable(ipc_bench_server
  ${IPC_BENCH_SOURCES}
)

add_dependencies(ipc_bench_server mig_mach_public_headers)

target_compile_options(ipc_bench_server PRIVATE
  -std=gnu11
  ${UROS_ARCH_FLAGS} -msse -msse2
  -fno-builtin
  -mstack-protector-guard=global
  
  -include stdint.h
)

# 🔴 The forkrace knobs are CACHE VARIABLES, not numbers to edit in the source.
#
# The suite's discriminating control is "same total volume, fewer threads":
# 8 threads wedge after ~100 operations, and the question is whether that is
# the oversubscription or the volume.  Answering it by editing two #defines and
# remembering to put them back is a control that eventually stays in -- so the
# knobs move here, where a campaign sets them and the build records what it
# was given.  Defaults are the values the ten-boot campaign used.
set(UROS_FORKRACE_THREADS 8 CACHE STRING
    "forkrace: worker threads (#558); more than the CPU count on purpose")
set(UROS_FORKRACE_ITERS 12500 CACHE STRING
    "forkrace: create/destroy pairs per worker (#558)")
# 🔥 Children that RUN, and how many are alive at once.  Zero is the suite as
# first written: a child that never runs never faults, so its pmap holds no
# mappings and pmap_destroy() takes nothing out of any pv list -- eight boots
# with the index unlocked came back clean under that shape, and could not have
# done otherwise.  A count gives every page of the region one pv entry per
# living child, and retiring one walks all of them while the others fault them
# back in.  ⚠️ A live child costs a stack, a thread and its faults, so lower
# the iteration count when raising this.
set(UROS_FORKRACE_LIVE 0 CACHE STRING
    "forkrace: live running children per worker (#558); 0 = children never run")

target_compile_definitions(ipc_bench_server PRIVATE
  MACH_IPC_COMPAT=0
  FORKRACE_THREADS=${UROS_FORKRACE_THREADS}
  FORKRACE_ITERS=${UROS_FORKRACE_ITERS}
  FORKRACE_LIVE=${UROS_FORKRACE_LIVE}
)

target_include_directories(ipc_bench_server PRIVATE
  # MIG-generated headers (ext2fs_server.h)
  ${CMAKE_CURRENT_BINARY_DIR}
  # ext2fs_types.h (imported by MIG-generated code)
  ${CMAKE_SOURCE_DIR}/src/servers/ext_server
  # pthread.h and machine/pthread_impl.h
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  ${UROS_LIBPTHREADS_MD}
  # Generated includes (mach/machine -> i386 symlink)
  ${CMAKE_BINARY_DIR}/generated/include
  # Mach services include (sa_mach.h, stdio.h, string.h)
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  # Kernel headers (mach/, device/, i386/)
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  # Top-level include
  ${CMAKE_SOURCE_DIR}/include
  # libgpu_console (mirror printf to gpu_server)
  ${CMAKE_SOURCE_DIR}/src/lib/libgpu_console
  # libvfs (libvfs.h, vfs_types.h)
  ${CMAKE_SOURCE_DIR}/src/lib/libvfs
  # exec_server (exec_types.h imported by MIG-generated exec.h)
  ${CMAKE_SOURCE_DIR}/src/servers/exec_server
  # proc_server (proc_types.h)
  ${CMAKE_SOURCE_DIR}/src/servers/proc_server
  # libblk (blk.h), and libcap, for the raw disk suite
  ${CMAKE_SOURCE_DIR}/src/lib/libblk
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
)

# Link against Mach userspace libraries.
# Same circular dependency resolution as bootstrap: --start-group/--end-group.
target_link_libraries(ipc_bench_server PRIVATE
  -Wl,--start-group
  libpthreads
  libmach
  libnetname
  libflipc2
  ${VFS_LIB}
  libgpu_console
  libblk
  $<$<STREQUAL:${UROS_TARGET_ARCH},x86_64>:libblkq>
  libcap
  -Wl,--end-group
)

# Linker flags: 32-bit static Mach binary, no host libc.
target_link_options(ipc_bench_server PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib
  -Wl,-e,__start_mach
  -Wl,--build-id=none
)

# #744: the policy that gives the raw disk suite its capability, on the scratch
# partition only (ipc_bench.manifest says why).  As gpu_server's.
set(IPC_BENCH_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/ipc_bench.cmf")
add_custom_command(
  OUTPUT ${IPC_BENCH_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${IPC_BENCH_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/ipc_bench.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/ipc_bench.manifest
  COMMENT "mkmanifest: ipc_bench.manifest -> ipc_bench.cmf"
  VERBATIM
)
add_custom_target(ipc_bench_manifest ALL DEPENDS ${IPC_BENCH_MANIFEST_OUT})
add_dependencies(ipc_bench_server ipc_bench_manifest)

set_target_properties(ipc_bench_server PROPERTIES
  OUTPUT_NAME "ipc_bench"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin"
)
