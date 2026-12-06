# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.16)
project(bootfb_test C)

# bootfb_test: the HAL gives the display device to bootfb, the module of chora
# for the framebuffer the loader lit, and it keeps it (#970).  The client half
# of hal.defs, made as fb_test makes it; no capability is asked, so no manifest.
#
# x86-64 only: bootfb draws on the framebuffer the kernel publishes (#499).
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)

set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${_K}
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_BFT_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(BFT_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_BFT_OUT} BFT_HAL)

add_executable(bootfb_test_bin bootfb_test.c ${BFT_HAL_GENERATED})

target_compile_options(bootfb_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(bootfb_test_bin PRIVATE MACH_IPC_COMPAT=0)

# ⚠️ The HAL's own directory before the generated one, for irq_claim_test's
# reason: migcom's names must not stand in front of the HAL's headers.
target_include_directories(bootfb_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_BFT_OUT}
  ${CMAKE_BINARY_DIR}/generated
  ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
  ${CMAKE_SOURCE_DIR}/src/lib/libmach
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${CMAKE_SOURCE_DIR}/uapi
  ${UROS_ARCH_INCLUDE}
  ${_K}
  ${CMAKE_SOURCE_DIR}/include)

target_link_libraries(bootfb_test_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libmach
  libnetname
  -Wl,--end-group)
add_dependencies(bootfb_test_bin libmach libpthreads libnetname
                 mig_mach_public_headers)

target_link_options(bootfb_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(bootfb_test_bin PROPERTIES
  OUTPUT_NAME "bootfb_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")
