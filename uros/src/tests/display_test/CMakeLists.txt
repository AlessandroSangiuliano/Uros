# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.16)
project(display_test C)

# display_test: the session bootfb serves on its chora's control port, asked
# as gpu_server will ask it (#970).  The client halves of display.defs and of
# hal.defs, and cap_server's user stubs from libcap, for the capability.
#
# x86-64 only, as bootfb is.
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)
set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${_K}
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_DT_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(DT_MIG_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/chora/display.defs
                        ${_DT_OUT} DT_DISPLAY)
list(APPEND DT_MIG_GENERATED ${DT_DISPLAY_GENERATED})
set(DT_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_DT_OUT} DT_HAL)
list(APPEND DT_MIG_GENERATED ${DT_HAL_GENERATED})

add_executable(display_test_bin display_test.c ${DT_MIG_GENERATED})

target_compile_options(display_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(display_test_bin PRIVATE MACH_IPC_COMPAT=0)

# ⚠️ The HAL's own directory before the generated one, for irq_claim_test's
# reason: migcom's names must not stand in front of the HAL's headers.
target_include_directories(display_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/servers/chora           # display_types.h
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_DT_OUT}
  ${CMAKE_BINARY_DIR}/generated                  # cap_server.h, libcap's
  ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
  ${CMAKE_SOURCE_DIR}/src/lib/libmach
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${CMAKE_SOURCE_DIR}/uapi
  ${UROS_ARCH_INCLUDE}
  ${_K}
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
  ${CMAKE_SOURCE_DIR}/include)

target_link_libraries(display_test_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libmach
  libcap
  libnetname
  -Wl,--end-group)

add_dependencies(display_test_bin libmach libpthreads libcap libnetname
                 mig_mach_public_headers)

target_link_options(display_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(display_test_bin PROPERTIES
  OUTPUT_NAME "display_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest goes into the bundle as display_test.cmf: bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line.
set(DT_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/display_test.cmf")
add_custom_command(
  OUTPUT ${DT_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${DT_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/display_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/display_test.manifest
  COMMENT "mkmanifest: display_test.manifest -> display_test.cmf"
  VERBATIM
)
add_custom_target(display_test_manifest ALL DEPENDS ${DT_MANIFEST_OUT})
add_dependencies(display_test_bin display_test_manifest)
