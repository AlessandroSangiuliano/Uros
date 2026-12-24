cmake_minimum_required(VERSION 3.16)
project(time_test C)

# time_test (#1024): the waits a program asks for, nanosleep() and mach_msg()'s
# receive timeout, timed by the TSC at the kernel's rate, and the processor time
# it is charged (#788).  musl_test's recipe, because nanosleep() is
# libposix-uros's; libmach comes with uros_libc.
if(NOT UROS_BUILD_MUSL)
  return()
endif()

add_executable(time_test_bin
  time_test.c
)

add_dependencies(time_test_bin mig_mach_public_headers musl_extproj)

set(MUSL_PREFIX ${CMAKE_BINARY_DIR}/src/contrib/musl-install)

target_compile_options(time_test_bin PRIVATE
  -std=gnu11
  ${UROS_ARCH_FLAGS} -msse -msse2
  -fstack-protector-strong
  -fno-builtin
  -Wall -Wextra
  -nostdinc
)

target_include_directories(time_test_bin BEFORE PRIVATE
  ${MUSL_PREFIX}/include
)

target_link_libraries(time_test_bin PRIVATE
  uros_libc
)

target_link_options(time_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib
  -Wl,-e,__start_mach
  -Wl,-u,__uros_libc_init
  -Wl,--build-id=none
)

set_target_properties(time_test_bin PROPERTIES
  OUTPUT_NAME "time_test"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin"
)
