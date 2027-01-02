# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.16)
project(gpu_test C)

# gpu_test: gpu_server on x86-64, the control plane above the display's
# module, as a client of libgpu_console sees it (#499, #970).  The client half
# of gpu_server.defs, for query_devices and text_sync, which libgpu_console
# does not make; libgpu_console itself for the rest; libcap's stubs.
#
# Built where gpu_server is (src/CMakeLists.txt), x86-64 only.
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

set(_K ${CMAKE_SOURCE_DIR}/src/mach_kernel)
set(_GS ${CMAKE_SOURCE_DIR}/src/servers/gpu_server)
set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${_K}
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_GT_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
set(GT_GPU_GENERATED)
add_mig_userland_client(${_GS}/gpu_server.defs ${_GT_OUT} GT_GPU)
# [4]: the display's driver, its state and how often the HAL started it.
set(GT_HAL_GENERATED)
add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                        ${_GT_OUT} GT_HAL)

add_executable(gpu_test_bin gpu_test.c
  ${CMAKE_SOURCE_DIR}/src/tests/chora_test/kill_by_name.c
  ${GT_GPU_GENERATED} ${GT_HAL_GENERATED})

target_compile_options(gpu_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -std=gnu11 -fno-builtin
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(gpu_test_bin PRIVATE MACH_IPC_COMPAT=0)

# ⚠️ The MIG directory first: its gpu_server.h is gpu_server.defs's client
# half, and gpu_server's own directory, which <gpu/...> and <mach/gpu_*.h>
# are found under, holds the server's internal gpu_server.h as well.
target_include_directories(gpu_test_bin PRIVATE
  ${_GT_OUT}
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/src/tests/chora_test
  ${CMAKE_SOURCE_DIR}/src/servers/hal_server
  ${CMAKE_SOURCE_DIR}/src/lib/libpci
  ${_GS}
  ${CMAKE_SOURCE_DIR}/src/lib/libgpu_console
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

target_link_libraries(gpu_test_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libmach
  libgpu_console
  libcap
  libnetname
  -Wl,--end-group)

add_dependencies(gpu_test_bin libmach libpthreads libgpu_console libcap
                 libnetname mig_mach_public_headers)

target_link_options(gpu_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(gpu_test_bin PROPERTIES
  OUTPUT_NAME "gpu_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# #204: the manifest goes into the bundle as gpu_test.cmf -- bootstrap
# provisions a task from "<name>.cmf" by the name in its configuration line --
# with the capabilities on gpu_server's resources its arms use.
set(GT_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/gpu_test.cmf")

add_custom_command(
  OUTPUT ${GT_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${GT_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/gpu_test.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/gpu_test.manifest
  COMMENT "mkmanifest: gpu_test.manifest -> gpu_test.cmf"
  VERBATIM
)

add_custom_target(gpu_test_manifest ALL DEPENDS ${GT_MANIFEST_OUT})
add_dependencies(gpu_test_bin gpu_test_manifest)
