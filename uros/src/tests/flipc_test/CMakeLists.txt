cmake_minimum_required(VERSION 3.16)
project(flipc_test C)

# ===========================================================================
# FLIPC v2's rings: the format, the order, and that whoever sleeps is woken (#430)
# ===========================================================================
#
# x86-64 only, as the list that runs it, flipc.conf: on i386 the library is the
# same, and its own suite has the benchmarks that go through it.
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

add_executable(flipc_test_bin flipc_test.c)

target_compile_options(flipc_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -msse -msse2 -std=gnu11 -fno-builtin -Wall -Wextra
  -mstack-protector-guard=global -include stdint.h)

target_compile_definitions(flipc_test_bin PRIVATE MACH_IPC_COMPAT=0)

target_include_directories(flipc_test_bin PRIVATE
  ${CMAKE_SOURCE_DIR}/src/mach_services/include/sa_mach
  ${CMAKE_SOURCE_DIR}/src/lib/libmach
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads/x86_64
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${CMAKE_SOURCE_DIR}/uapi
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/include)

# The group because libpthreads and libmach reach into each other, and the
# libraries above them into both.
target_link_libraries(flipc_test_bin PRIVATE
  -Wl,--start-group
  libflipc2
  libnetname
  libpthreads
  libmach
  -Wl,--end-group)
add_dependencies(flipc_test_bin libflipc2 libnetname libpthreads libmach
                 mig_mach_public_headers)

target_link_options(flipc_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(flipc_test_bin PROPERTIES
  OUTPUT_NAME "flipc_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/uros/${UROS_TARGET_ARCH}/user/sbin")
