# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# #619: a device whose claim has ended writes no memory.  In a list of its own,
# stop.conf, which GRUB entries 82 and 83 read.
cmake_minimum_required(VERSION 3.16)
project(dma_stop_test C)

# dma_stop_test: devices that share a requester id (#1179).  The client
# halves of device_master.defs and hal.defs, as chora_test makes them --
# add_mig_userland, never scripts/mig, for their reason -- and cap_server's
# user stubs from libcap, for a capability asked on a child's port.
#
# x86-64 only: i386 has no engine, and no device has a domain there.
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)

set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${_K}
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_DS_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(DS_MIG_GENERATED)
add_mig_userland(${UROS_UAPI_DIR}/device/device_master.defs ${_DS_OUT} DS_MIG)
list(REMOVE_ITEM DS_MIG_GENERATED ${_DS_OUT}/device_master_server.c)

set(DS_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_DS_OUT} DS_HAL)
list(APPEND DS_MIG_GENERATED ${DS_HAL_GENERATED})

add_executable(dma_stop_test_bin dma_stop_test.c ${DS_MIG_GENERATED})

target_compile_options(dma_stop_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(dma_stop_test_bin PRIVATE MACH_IPC_COMPAT=0)

# ⚠️ The HAL's own directory before the generated one, for irq_claim_test's
# reason: migcom's names must not stand in front of the HAL's headers.
target_include_directories(dma_stop_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_DS_OUT}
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

target_link_libraries(dma_stop_test_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libmach
  libcap
  libnetname
  -Wl,--end-group)
add_dependencies(dma_stop_test_bin libmach libpthreads libcap libnetname
                 mig_mach_public_headers)

target_link_options(dma_stop_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(dma_stop_test_bin PROPERTIES
  OUTPUT_NAME "dma_stop_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest goes into the bundle as dma_stop_test.cmf: bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line.
set(DS_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/dma_stop_test.cmf")

add_custom_command(
  OUTPUT ${DS_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${DS_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/dma_stop_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/dma_stop_test.manifest
  COMMENT "mkmanifest: dma_stop_test.manifest -> dma_stop_test.cmf"
  VERBATIM
)

add_custom_target(dma_stop_test_manifest ALL DEPENDS ${DS_MANIFEST_OUT})
add_dependencies(dma_stop_test_bin dma_stop_test_manifest)
