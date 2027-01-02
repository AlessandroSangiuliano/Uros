# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# #967: the partitions of chora's disks, by the names that their tables give them.  In a list
# of its own, volumes.conf, which GRUB entry 89 reads.
cmake_minimum_required(VERSION 3.16)
project(volume_test C)

# The client halves of device_master.defs, for buffers, of blkq.defs, for what libblkq does not
# do, and of hal.defs, to stop a driver -- add_mig_userland, never scripts/mig, for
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

set(_VT_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(VT_MIG_GENERATED)
add_mig_userland(${UROS_UAPI_DIR}/device/device_master.defs ${_VT_OUT} VT_MIG)
list(REMOVE_ITEM VT_MIG_GENERATED ${_VT_OUT}/device_master_server.c)

set(VT_BLKQ_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/lib/libblk/blkq.defs ${_VT_OUT}
                        VT_BLKQ)
list(APPEND VT_MIG_GENERATED ${VT_BLKQ_GENERATED})
set(VT_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_VT_OUT} VT_HAL)
list(APPEND VT_MIG_GENERATED ${VT_HAL_GENERATED})

# What it uses a disk by is blkq_test's.
set(_USE ${CMAKE_SOURCE_DIR}/src/tests/blkq_test)

add_executable(volume_test_bin volume_test.c ${_USE}/disk_use.c ${VT_MIG_GENERATED})

target_compile_options(volume_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(volume_test_bin PRIVATE MACH_IPC_COMPAT=0)

target_include_directories(volume_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${_USE}
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_VT_OUT}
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

target_link_libraries(volume_test_bin PRIVATE
  -Wl,--start-group
  libblk
  libblkq
  libflipc2
  libpthreads
  libmach
  libcap
  libnetname
  -Wl,--end-group)
add_dependencies(volume_test_bin libblk libblkq libflipc2 libmach libpthreads libcap libnetname
                 mig_mach_public_headers)

target_link_options(volume_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(volume_test_bin PROPERTIES
  OUTPUT_NAME "volume_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest goes into the bundle as volume_test.cmf: bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line.
set(VT_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/volume_test.cmf")

add_custom_command(
  OUTPUT ${VT_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${VT_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/volume_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/volume_test.manifest
  COMMENT "mkmanifest: volume_test.manifest -> volume_test.cmf"
  VERBATIM
)

add_custom_target(volume_test_manifest ALL DEPENDS ${VT_MANIFEST_OUT})
add_dependencies(volume_test_bin volume_test_manifest)
