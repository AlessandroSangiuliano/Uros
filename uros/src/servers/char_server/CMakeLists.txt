cmake_minimum_required(VERSION 3.16)
project(char_server C)

# Mirror gpu_server CMakeLists structure.

set(CHAR_COMPILE_OPTIONS
  -std=gnu11
  ${UROS_ARCH_FLAGS} -msse -msse2
  -fno-builtin
  -mstack-protector-guard=global
  
  -include stdint.h
)

set(CHAR_INCLUDE_DIRS
  ${CMAKE_CURRENT_BINARY_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/lib/libdl
  ${CMAKE_SOURCE_DIR}/src/lib/libmodload
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
  ${CMAKE_SOURCE_DIR}/src/lib/libgpu_console
  ${CMAKE_SOURCE_DIR}/src/servers/proc_server
  # vt/vt_ipc.h lives with the terminal server that defines it
  ${CMAKE_SOURCE_DIR}/src/servers/virtual_terminal_server
  ${CMAKE_BINARY_DIR}/generated/include
  # Mach services include (mach.h, sa_mach.h, stdio.h, string.h)
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  # <string.h> lives in sa_mach/, not in the directory above it (#506,
  # same class as #495): without this root it came from the host's glibc.
  ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  ${UROS_LIBPTHREADS_MD}
  ${CMAKE_BINARY_DIR}/generated
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/include
)

# ===========================================================================
# MIG: device_master.defs — user stubs for back-end modules
# (ps2.so claims the 8042's ports through them, uart.so reads and writes
# COM1's: device_io_port_claim, device_io_port_read/write).
# ===========================================================================

set(MIG_SCRIPT ${CMAKE_SOURCE_DIR}/../scripts/mig)
set(DEVICE_MASTER_DEFS ${UROS_UAPI_DIR}/device/device_master.defs)

set(DM_USER_C   ${CMAKE_CURRENT_BINARY_DIR}/device_master_user.c)
set(DM_USER_H   ${CMAKE_CURRENT_BINARY_DIR}/device_master.h)
set(DM_SERVER_C ${CMAKE_CURRENT_BINARY_DIR}/device_master_server.c)
set(DM_SERVER_H ${CMAKE_CURRENT_BINARY_DIR}/device_master_server.h)

add_custom_command(
  OUTPUT ${DM_USER_C} ${DM_USER_H} ${DM_SERVER_C} ${DM_SERVER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -header ${DM_USER_H}
    -sheader ${DM_SERVER_H}
    -user ${DM_USER_C}
    -server ${DM_SERVER_C}
    ${DEVICE_MASTER_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${DEVICE_MASTER_DEFS}
  COMMENT "MIG: device_master.defs (user stubs for char_server modules)"
  VERBATIM
)

# 🔥 A TARGET OF ITS OWN, AND IT HAD TO BECOME ONE (#497).
#
# These four files used to be listed among char_server's sources, which made
# the executable their owner -- and char_server add_dependencies() on all four
# modules, so the generated header transitively depended on uart.so.  That was
# harmless for exactly as long as no module included it.
#
# uart.so includes it now, to reach device_io_port_read/write -- and ps2.so,
# to claim the 8042's ports -- and the graph closed on itself:
#
#	uart.so -> uart.c.o -> device_master.h -> ... -> uart.so
#
# 🔑 The header is not char_server's, it is the SUBSYSTEM's -- the comment
# eight lines above has said so since it was written, "user stubs for
# char_server MODULES" -- and a file that two targets use should be owned by
# neither.
add_custom_target(char_mig_device_master
  DEPENDS ${DM_USER_C} ${DM_USER_H} ${DM_SERVER_C} ${DM_SERVER_H})

# ===========================================================================
# MIG: proc.defs — user stubs for proc_server RPCs (proc_set_ctty +
# proc_tcsetpgrp / proc_tcgetpgrp).  Wired in #275.1 so the tty class
# can claim the controlling terminal of the calling session.  Same
# pattern as device_master.defs above.
# ===========================================================================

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
  COMMENT "MIG: proc.defs (user stubs for char_server tty class)"
  VERBATIM
)

# ===========================================================================
# MIG: char_server.defs — server stubs for char_server, user stubs for clients
# ===========================================================================

set(CHAR_DEFS ${CMAKE_CURRENT_SOURCE_DIR}/char_server.defs)

set(CHAR_USER_C   ${CMAKE_CURRENT_BINARY_DIR}/char_server_user.c)
set(CHAR_USER_H   ${CMAKE_CURRENT_BINARY_DIR}/char_server.h)
set(CHAR_SERVER_C ${CMAKE_CURRENT_BINARY_DIR}/char_server_mig_impl.c)
set(CHAR_SERVER_H ${CMAKE_CURRENT_BINARY_DIR}/char_server_mig.h)

add_custom_command(
  OUTPUT ${CHAR_USER_C} ${CHAR_USER_H} ${CHAR_SERVER_C} ${CHAR_SERVER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -header ${CHAR_USER_H}
    -sheader ${CHAR_SERVER_H}
    -user ${CHAR_USER_C}
    -server ${CHAR_SERVER_C}
    ${CHAR_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${CHAR_DEFS}
  COMMENT "MIG: char_server.defs (server stubs for char_server)"
  VERBATIM
)

# ===========================================================================
# Back-end modules — compiled as .so, loaded at runtime via libmodload
# from /mach_servers/modules/char/.  Symbol convention:
# `<name>_module_ops` of type char_module_ops_t.
# ===========================================================================

# 🔴 WHAT EVERY MODULE IS ORDERED AFTER, SAID ONCE (#1014).
#
# The modules share CHAR_INCLUDE_DIRS, which puts device_master.h, made by
# char_mig_device_master, and <pthread.h>, whose <machine/pthread_impl.h>
# libpthreads publishes at build time (pthread_impl_published), within reach of
# each -- and none links libpthreads or carries the MIG stubs among its
# sources.  A module that included either header without being ordered after
# its maker compiled in a full build, where the header happened to be made
# first, and failed when built alone: ps2.so at device_master.h, uart.so at
# machine/pthread_impl.h.  So every module is ordered after all of them, and
# one that includes either later needs nothing more.
set(CHAR_MODULE_DEPS mig_mach_public_headers char_mig_device_master
    pthread_impl_published)

# --- PS/2 keyboard module (#206) ---
add_library(char_ps2_module SHARED
  modules/ps2.c
  modules/ssp_module_stub.c
)
add_dependencies(char_ps2_module ${CHAR_MODULE_DEPS})
target_compile_options(char_ps2_module PRIVATE ${CHAR_COMPILE_OPTIONS} -fPIC)
target_compile_definitions(char_ps2_module PRIVATE MACH_IPC_COMPAT=0)
# PS2_DEBUG_TRACE (per-scancode console trace) was bring-up scaffolding;
# now that the shell consumes the events it just spams the console on
# every keypress.  Re-add -DPS2_DEBUG_TRACE here for low-level debugging.
target_include_directories(char_ps2_module PRIVATE ${CHAR_INCLUDE_DIRS})
set_target_properties(char_ps2_module PROPERTIES
  OUTPUT_NAME "ps2"
  PREFIX ""
  SUFFIX ".so"
  LINK_FLAGS "-shared ${UROS_ARCH_FLAGS_STR} -nostdlib -Wl,--build-id=none -Wl,--unresolved-symbols=ignore-all -Wl,--hash-style=sysv"
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/modules/char"
)

# --- PS/2 mouse module (#215) ---
add_library(char_ps2_mouse_module SHARED
  modules/ps2_mouse.c
  modules/ssp_module_stub.c
)
add_dependencies(char_ps2_mouse_module ${CHAR_MODULE_DEPS})
target_compile_options(char_ps2_mouse_module PRIVATE ${CHAR_COMPILE_OPTIONS} -fPIC)
target_compile_definitions(char_ps2_mouse_module PRIVATE MACH_IPC_COMPAT=0)
# PS2_MOUSE_DEBUG_TRACE (per-packet dx/dy + per-AUX-byte trace) was bring-up
# scaffolding; issued from the IRQ handler it floods the console — and the gpu
# console mirror (#363) — on every mouse move ("the mouse explodes").  printf
# from interrupt context is a rule we don't break.  Re-add -DPS2_MOUSE_DEBUG_TRACE
# here for low-level debugging.
target_include_directories(char_ps2_mouse_module PRIVATE ${CHAR_INCLUDE_DIRS})
set_target_properties(char_ps2_mouse_module PROPERTIES
  OUTPUT_NAME "ps2_mouse"
  PREFIX ""
  SUFFIX ".so"
  LINK_FLAGS "-shared ${UROS_ARCH_FLAGS_STR} -nostdlib -Wl,--build-id=none -Wl,--unresolved-symbols=ignore-all -Wl,--hash-style=sysv"
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/modules/char"
)

# --- 16550 UART module (#207) ---
add_library(char_uart_module SHARED
  modules/uart.c
  modules/ssp_module_stub.c
)
add_dependencies(char_uart_module ${CHAR_MODULE_DEPS})
target_compile_options(char_uart_module PRIVATE ${CHAR_COMPILE_OPTIONS} -fPIC)
target_compile_definitions(char_uart_module PRIVATE MACH_IPC_COMPAT=0)
# UART_DEBUG_TRACE (per-RX-byte + per-IRQ console trace) was bring-up
# scaffolding; now that the shell consumes the stream it just spams the
# console on every keypress.  Re-add -DUART_DEBUG_TRACE here to bring it
# back for low-level debugging.
target_include_directories(char_uart_module PRIVATE ${CHAR_INCLUDE_DIRS})
set_target_properties(char_uart_module PROPERTIES
  OUTPUT_NAME "uart"
  PREFIX ""
  SUFFIX ".so"
  LINK_FLAGS "-shared ${UROS_ARCH_FLAGS_STR} -nostdlib -Wl,--build-id=none -Wl,--unresolved-symbols=ignore-all -Wl,--hash-style=sysv"
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/modules/char"
)

# --- On-screen console TTY module (#363) ---
# Virtual TTY: gpu_console_puts() out (resolved from the char_server
# executable at load), ps2 key events in via the in-process loopback.
add_library(char_console_module SHARED
  modules/console.c
  modules/ssp_module_stub.c
)
add_dependencies(char_console_module ${CHAR_MODULE_DEPS})
target_compile_options(char_console_module PRIVATE ${CHAR_COMPILE_OPTIONS} -fPIC)
target_compile_definitions(char_console_module PRIVATE MACH_IPC_COMPAT=0)
target_include_directories(char_console_module PRIVATE ${CHAR_INCLUDE_DIRS})
set_target_properties(char_console_module PROPERTIES
  OUTPUT_NAME "console"
  PREFIX ""
  SUFFIX ".so"
  LINK_FLAGS "-shared ${UROS_ARCH_FLAGS_STR} -nostdlib -Wl,--build-id=none -Wl,--unresolved-symbols=ignore-all -Wl,--hash-style=sysv"
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/modules/char"
)

# ===========================================================================
# char_server executable
# ===========================================================================

set(CHAR_SOURCES
  main.c
  core.c
  char_mig.c
  klog_forward.c
  ${CHAR_SERVER_C}
  # core.c calls device_intr_register / device_intr_unregister
  # directly to wire module IRQs into the port set (#206).
  ${DM_USER_C}
  # #275.1: char_mig.c's tty_acquire_ctty handler RPCs proc_server.
  ${PROC_USER_C}
  ${CMAKE_BINARY_DIR}/generated/cap_revoke_server.c
)

set_source_files_properties(
  ${CMAKE_BINARY_DIR}/generated/cap_revoke_server.c
  ${CMAKE_BINARY_DIR}/generated/cap_revoke_server.h
  PROPERTIES GENERATED TRUE
)

add_executable(char_server
  ${CHAR_SOURCES}
  ${CHAR_USER_H}
  ${CHAR_SERVER_H}
  ${PROC_USER_H}
)

add_dependencies(char_server mig_mach_public_headers libcap mig_cap_revoke
		 char_mig_device_master
		 char_ps2_module char_uart_module char_ps2_mouse_module
		 char_console_module)

# #744: the policy that lets this server subscribe to revocation notices,
# which it needs for a revoked token to stop receiving keys.  As gpu_server's.
set(CHAR_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/char_server.cmf")
add_custom_command(
  OUTPUT ${CHAR_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${CHAR_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/char_server.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/char_server.manifest
  COMMENT "mkmanifest: char_server.manifest -> char_server.cmf"
  VERBATIM
)
add_custom_target(char_server_manifest ALL DEPENDS ${CHAR_MANIFEST_OUT})
add_dependencies(char_server char_server_manifest)

target_compile_options(char_server PRIVATE ${CHAR_COMPILE_OPTIONS} -fPIC)
target_compile_definitions(char_server PRIVATE MACH_IPC_COMPAT=0)
target_include_directories(char_server PRIVATE ${CHAR_INCLUDE_DIRS})

target_link_libraries(char_server PRIVATE
  -Wl,--start-group
  libmodload
  libdl
  libpthreads
  libmach
  libnetname
  libcap
  libgpu_console
  -Wl,--end-group
)

# 🔥 WHAT A MODULE NEEDS AND THE SERVER DOES NOT (#497).
#
# Modules are dlopen'd into this executable and resolve their undefined
# symbols against ITS .dynsym, so a symbol the server never calls itself is
# not in the binary and the module cannot find it.  uart.so took a
# pthread_mutex when it gained a second writer; char_server uses pthread_create
# and no mutex of its own, so the three mutex entry points were dropped by the
# linker and the module stopped loading -- "no back-end modules loaded", with
# no serial port and no error naming a symbol.
#
# ⚠️ AND THE LINK OF THE MODULE DID NOT COMPLAIN, because a module links with
# `--unresolved-symbols=ignore-all'.  The failure is deferred to load time by
# construction, so the build cannot be the thing that catches this; the check
# is `nm -D' on both files, and it is worth doing whenever a module reaches for
# something new.
set(CHAR_MODULE_NEEDS
  -Wl,-u,pthread_mutex_init
  -Wl,-u,pthread_mutex_lock
  -Wl,-u,pthread_mutex_trylock
  -Wl,-u,pthread_mutex_unlock)

target_link_options(char_server PRIVATE
  ${UROS_ARCH_FLAGS} -pie -nostdlib
  -Wl,-e,__start_mach
  -Wl,--no-dynamic-linker
  -Wl,--export-dynamic
  -Wl,--hash-style=sysv
  -Wl,--build-id=none
  ${CHAR_MODULE_NEEDS}
)

set_target_properties(char_server PROPERTIES
  OUTPUT_NAME "char_server"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin"
)
