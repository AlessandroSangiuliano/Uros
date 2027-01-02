cmake_minimum_required(VERSION 3.16)
project(libblk C)

# blk_cap.c is an object of its own, for libcap: bootstrap and the default pager show a
# capability by themselves, and link nothing that it needs (#965).
add_library(libblk STATIC blk.c blk_cap.c)

add_dependencies(libblk mig_device_header mig_mach_public_headers)

target_compile_options(libblk PRIVATE
  -std=gnu11 -fno-builtin  -mstack-protector-guard=global
  -include stdint.h ${UROS_ARCH_FLAGS} -msse -msse2
)

target_compile_definitions(libblk PRIVATE
  MACH_IPC_COMPAT=0
)

target_include_directories(libblk PUBLIC
  # blk.h header
  ${CMAKE_CURRENT_SOURCE_DIR}
)

target_include_directories(libblk PRIVATE
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
  ${CMAKE_SOURCE_DIR}/uapi
  ${CMAKE_SOURCE_DIR}/include
)

set_target_properties(libblk PROPERTIES
  OUTPUT_NAME "blk"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/lib"
)

# ===========================================================================
# libblkq: a disk's queue, from the side that asks (#965)
# ===========================================================================
#
# chora serves disks by it, and there is no chora on i386, so neither is this.  A library
# of its own: whoever uses it links FLIPC's, libcap and libpthreads besides.

if(UROS_TARGET_ARCH STREQUAL "x86_64")
  set(UROS_MIG_USERLAND_INCLUDES
      -I${UROS_ARCH_INCLUDE}
      -I${CMAKE_SOURCE_DIR}/src/mach_kernel)
  set(_BLKQ_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
  add_mig_userland_client(${CMAKE_CURRENT_SOURCE_DIR}/blkq.defs ${_BLKQ_OUT} BLKQ)
  # And device_master.defs's, for the memory that copies go through.  A program that has
  # those stubs already keeps its own: an archive's member is taken for what is missing.
  set(BLKQ_DM_GENERATED)
  add_mig_userland_client(${UROS_UAPI_DIR}/device/device_master.defs ${_BLKQ_OUT}
                          BLKQ_DM)

  # And hal.defs's and chora.defs's, for what becomes of a driver that has died (#968).
  set(BLKQ_HAL_GENERATED)
  add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/hal_server/hal.defs
                          ${_BLKQ_OUT} BLKQ_HAL)
  set(BLKQ_CHORA_GENERATED)
  add_mig_userland_client(${CMAKE_SOURCE_DIR}/src/servers/chora/chora.defs
                          ${_BLKQ_OUT} BLKQ_CHORA)

  add_library(libblkq STATIC blk_queue.c blk_by_queue.c blk_driver.c
              ${BLKQ_GENERATED} ${BLKQ_DM_GENERATED} ${BLKQ_HAL_GENERATED}
              ${BLKQ_CHORA_GENERATED})

  add_dependencies(libblkq mig_device_header mig_mach_public_headers
                   pthread_impl_published)

  target_compile_options(libblkq PRIVATE
    -std=gnu11 ${UROS_ARCH_FLAGS} -msse -msse2 -fno-builtin -fPIC -Wall -Wextra
    -mstack-protector-guard=global -include stdint.h)

  target_compile_definitions(libblkq PRIVATE MACH_IPC_COMPAT=0)

  target_include_directories(libblkq PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(libblkq PRIVATE
    ${_BLKQ_OUT}
    ${CMAKE_SOURCE_DIR}/src/servers/hal_server
    ${CMAKE_SOURCE_DIR}/src/lib/libpci
    ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
    ${CMAKE_SOURCE_DIR}/src/lib/libmach
    ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
    ${UROS_LIBPTHREADS_MD}
    ${CMAKE_BINARY_DIR}/generated/include
    ${CMAKE_SOURCE_DIR}/src/mach_services/include
    ${CMAKE_SOURCE_DIR}/uapi
    ${UROS_ARCH_INCLUDE}
    ${CMAKE_SOURCE_DIR}/src/mach_kernel
    ${CMAKE_SOURCE_DIR}/src/lib/libcap
    ${CMAKE_SOURCE_DIR}/include)

  set_target_properties(libblkq PROPERTIES
    OUTPUT_NAME "blkq"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/lib")
endif()
