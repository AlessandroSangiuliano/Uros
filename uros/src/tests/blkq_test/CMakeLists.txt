# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# #965: chora's disks by the queues that they are served by.  In a list of its own,
# blkq.conf, which GRUB entry 87 reads.
cmake_minimum_required(VERSION 3.16)
project(blkq_test C)

# The client halves of device_master.defs, for buffers, and of blkq.defs, for what libblkq
# does not do -- add_mig_userland, never scripts/mig, for irq_claim_test's reason.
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

set(_BQ_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(BQ_MIG_GENERATED)
add_mig_userland(${UROS_UAPI_DIR}/device/device_master.defs ${_BQ_OUT} BQ_MIG)
list(REMOVE_ITEM BQ_MIG_GENERATED ${_BQ_OUT}/device_master_server.c)

set(BQ_BLKQ_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/lib/libblk/blkq.defs ${_BQ_OUT}
                        BQ_BLKQ)
list(APPEND BQ_MIG_GENERATED ${BQ_BLKQ_GENERATED})

add_executable(blkq_test_bin blkq_test.c disk_use.c ${BQ_MIG_GENERATED})

target_compile_options(blkq_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(blkq_test_bin PRIVATE MACH_IPC_COMPAT=0)

target_include_directories(blkq_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${_BQ_OUT}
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

target_link_libraries(blkq_test_bin PRIVATE
  -Wl,--start-group
  libblkq
  libflipc2
  libpthreads
  libmach
  libcap
  libnetname
  -Wl,--end-group)
add_dependencies(blkq_test_bin libblkq libflipc2 libmach libpthreads libcap libnetname
                 mig_mach_public_headers)

target_link_options(blkq_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(blkq_test_bin PROPERTIES
  OUTPUT_NAME "blkq_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest goes into the bundle as blkq_test.cmf: bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line.
set(BQ_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/blkq_test.cmf")

add_custom_command(
  OUTPUT ${BQ_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${BQ_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/blkq_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/blkq_test.manifest
  COMMENT "mkmanifest: blkq_test.manifest -> blkq_test.cmf"
  VERBATIM
)

add_custom_target(blkq_test_manifest ALL DEPENDS ${BQ_MANIFEST_OUT})
add_dependencies(blkq_test_bin blkq_test_manifest)
