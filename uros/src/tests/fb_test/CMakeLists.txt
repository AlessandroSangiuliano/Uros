# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.16)
project(fb_test C)

# fb_test: the framebuffer the loader lit, as the kernel publishes it, and the
# console stepping back while a task maps it (#499).  The client halves of
# device_master.defs and hal.defs, made as pci_function_test makes them, and
# cap_server's user stubs from libcap, for the claim's capability.
#
# x86-64 only: i386 publishes no framebuffer (device_md_framebuffer()).
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)

set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${_K}
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_FB_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(FB_MIG_GENERATED)
add_mig_userland(${UROS_UAPI_DIR}/device/device_master.defs ${_FB_OUT} FB_MIG)
list(REMOVE_ITEM FB_MIG_GENERATED ${_FB_OUT}/device_master_server.c)

set(FB_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_FB_OUT} FB_HAL)
list(APPEND FB_MIG_GENERATED ${FB_HAL_GENERATED})

add_executable(fb_test_bin fb_test.c ${FB_MIG_GENERATED})

target_compile_options(fb_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(fb_test_bin PRIVATE MACH_IPC_COMPAT=0)

# ⚠️ The HAL's own directory before the generated one, for irq_claim_test's
# reason: migcom's names must not stand in front of the HAL's headers.
target_include_directories(fb_test_bin PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_FB_OUT}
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

target_link_libraries(fb_test_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libmach
  libcap
  libnetname
  -Wl,--end-group)
add_dependencies(fb_test_bin libmach libpthreads libcap libnetname
                 mig_mach_public_headers)

target_link_options(fb_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(fb_test_bin PROPERTIES
  OUTPUT_NAME "fb_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest goes into the bundle as fb_test.cmf: bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line.
set(FB_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/fb_test.cmf")

add_custom_command(
  OUTPUT ${FB_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${FB_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/fb_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/fb_test.manifest
  COMMENT "mkmanifest: fb_test.manifest -> fb_test.cmf"
  VERBATIM
)

add_custom_target(fb_test_manifest ALL DEPENDS ${FB_MANIFEST_OUT})
add_dependencies(fb_test_bin fb_test_manifest)
