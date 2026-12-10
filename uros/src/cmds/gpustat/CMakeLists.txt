cmake_minimum_required(VERSION 3.16)
project(gpustat C)

# MIG: client stubs for gpu_server.defs (gpu_query_stats).
set(MIG_SCRIPT   ${CMAKE_SOURCE_DIR}/../scripts/mig)
set(GPU_DEFS     ${CMAKE_SOURCE_DIR}/src/servers/gpu_server/gpu_server.defs)
set(GPU_USER_C   ${CMAKE_CURRENT_BINARY_DIR}/gpustat_gpu_user.c)
set(GPU_USER_H   ${CMAKE_CURRENT_BINARY_DIR}/gpu_server.h)

add_custom_command(
  OUTPUT ${GPU_USER_C} ${GPU_USER_H}
  COMMAND ${MIG_SCRIPT}
    -cpp ${CMAKE_C_COMPILER}
    -migcom $<TARGET_FILE:migcom>
    ${UROS_MIG_TARGET_ARGS}
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    # gpu_server.defs imports <mach/gpu_server_types.h>, which lives beside it
    -I${CMAKE_SOURCE_DIR}/src/servers/gpu_server
    -header ${GPU_USER_H}
    -user ${GPU_USER_C}
    ${GPU_DEFS}
  DEPENDS migcom ${UROS_MIG_COMMON_DEFS} ${GPU_DEFS}
  COMMENT "MIG: gpu_server.defs (user stubs for gpustat)"
  VERBATIM
)

add_executable(gpustat_bin
  gpustat.c
  ${GPU_USER_C}
  ${GPU_USER_H}
)

add_dependencies(gpustat_bin mig_mach_public_headers)

target_compile_options(gpustat_bin PRIVATE
  -std=gnu11
  ${UROS_ARCH_FLAGS} -msse -msse2
  -fno-builtin
  -mstack-protector-guard=global
  
  -include stdint.h
)

target_compile_definitions(gpustat_bin PRIVATE
  MACH_IPC_COMPAT=0
)

target_include_directories(gpustat_bin PRIVATE
  ${CMAKE_CURRENT_BINARY_DIR}                          # gpu_server.h (MIG)
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  # gpu/ and mach/gpu_*.h live with the server that defines them
  ${CMAKE_SOURCE_DIR}/src/servers/gpu_server
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
)

target_link_libraries(gpustat_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libnetname
  libcap
  libmach
  -Wl,--end-group
)

target_link_options(gpustat_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib
  -Wl,-e,__start_mach
  -Wl,--build-id=none
)

set_target_properties(gpustat_bin PROPERTIES
  OUTPUT_NAME "gpustat"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin"
)

# #204: the manifest, gpustat.cmf: gpu_server's counters are an
# administrator's, and a capability for them is one a manifest grants.
set(GPUSTAT_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/gpustat.cmf")

add_custom_command(
  OUTPUT ${GPUSTAT_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${GPUSTAT_MANIFEST_OUT}
          ${CMAKE_CURRENT_SOURCE_DIR}/gpustat.manifest
  DEPENDS mkmanifest ${CMAKE_CURRENT_SOURCE_DIR}/gpustat.manifest
  COMMENT "mkmanifest: gpustat.manifest -> gpustat.cmf"
  VERBATIM
)

add_custom_target(gpustat_manifest ALL DEPENDS ${GPUSTAT_MANIFEST_OUT})
add_dependencies(gpustat_bin gpustat_manifest)
