# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# #968: the driver of a disk killed while the disk is in use, by a file system and by libblk.  In
# a list of its own, killed.conf, which GRUB entry 91 reads.
cmake_minimum_required(VERSION 3.16)
project(driver_killed_test C)

# The client halves of device_master.defs, for buffers, of blkq.defs, for what libblkq does not
# do, and of hal.defs, for the drivers -- add_mig_userland, never scripts/mig, for
# irq_claim_test's reason.
#
# x86-64 only: there is no chora on i386.
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)

set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${_K}
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_DK_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(DK_MIG_GENERATED)
add_mig_userland(${UROS_UAPI_DIR}/device/device_master.defs ${_DK_OUT} DK_MIG)
list(REMOVE_ITEM DK_MIG_GENERATED ${_DK_OUT}/device_master_server.c)

set(DK_BLKQ_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/lib/libblk/blkq.defs ${_DK_OUT}
                        DK_BLKQ)
list(APPEND DK_MIG_GENERATED ${DK_BLKQ_GENERATED})
set(DK_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_DK_OUT} DK_HAL)
list(APPEND DK_MIG_GENERATED ${DK_HAL_GENERATED})

# What it lends a disk is blkq_test's, and what it kills by chora_test's.
set(_USE ${CMAKE_SOURCE_DIR}/src/tests/blkq_test)
set(_KILL ${CMAKE_SOURCE_DIR}/src/tests/chora_test)

add_executable(driver_killed_test_bin driver_killed_test.c ${_USE}/disk_use.c
               ${_KILL}/kill_by_name.c ${DK_MIG_GENERATED})

target_compile_options(driver_killed_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(driver_killed_test_bin PRIVATE MACH_IPC_COMPAT=0)

target_include_directories(driver_killed_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${_USE}
  ${_KILL}
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_DK_OUT}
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
  ${CMAKE_SOURCE_DIR}/src/lib/libblk
  ${CMAKE_SOURCE_DIR}/include)

target_link_libraries(driver_killed_test_bin PRIVATE
  -Wl,--start-group
  libvfs
  libblk
  libblkq
  libflipc2
  libpthreads
  libmach
  libcap
  libnetname
  -Wl,--end-group)
add_dependencies(driver_killed_test_bin libvfs libblk libblkq libflipc2 libmach libpthreads libcap libnetname
                 mig_mach_public_headers)

target_link_options(driver_killed_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(driver_killed_test_bin PROPERTIES
  OUTPUT_NAME "driver_killed_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest goes into the bundle as driver_killed_test.cmf: bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line.
set(DK_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/driver_killed_test.cmf")

add_custom_command(
  OUTPUT ${DK_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${DK_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/driver_killed_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/driver_killed_test.manifest
  COMMENT "mkmanifest: driver_killed_test.manifest -> driver_killed_test.cmf"
  VERBATIM
)

add_custom_target(driver_killed_test_manifest ALL DEPENDS ${DK_MANIFEST_OUT})
add_dependencies(driver_killed_test_bin driver_killed_test_manifest)
