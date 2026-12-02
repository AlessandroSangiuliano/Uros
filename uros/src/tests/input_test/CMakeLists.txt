cmake_minimum_required(VERSION 3.16)
project(input_test C)

# ===========================================================================
# A subscriber to the 8042's two modules (#1057, #1042)
# ===========================================================================
#
# input_test subscribes to char_server's keyboard and mouse and counts what
# they deliver; scripts/ps2-input-x86_64.py types and moves the mouse through
# qemu's monitor and compares.  Bundled only with UROS_BUNDLE_PS2, beside
# ps2.so and ps2_mouse.so.
#
# x86-64 only, for char_test's reason: the modules crossed with #1057, and
# i386 is not where they are asked.
if(UROS_TARGET_ARCH STREQUAL "i386")
  return()
endif()

# char_server.defs, user half only, for char_test's reasons: the server half
# is char_server's, and char_server.defs imports <mach/char_server_types.h>,
# which lives under src/servers/char_server/mach/.
set(UROS_MIG_USERLAND_INCLUDES
    -I${UROS_ARCH_INCLUDE}
    -I${CMAKE_SOURCE_DIR}/src/mach_kernel
    -I${CMAKE_SOURCE_DIR}/src/servers/char_server
    -I${CMAKE_SOURCE_DIR}/src/mach_services/include/servers)

set(_INT_OUT ${CMAKE_CURRENT_BINARY_DIR}/mig)
add_mig_userland_client(
  ${CMAKE_SOURCE_DIR}/src/servers/char_server/char_server.defs
  ${_INT_OUT} INT_MIG)

add_executable(input_test_bin input_test.c ${INT_MIG_GENERATED})

add_dependencies(input_test_bin libmach libpthreads libnetname libcap
                 mig_mach_public_headers)

target_compile_options(input_test_bin PRIVATE
  -std=gnu11
  ${UROS_ARCH_FLAGS} -msse -msse2
  -fno-builtin
  -mstack-protector-guard=global
  -include stdint.h)

target_compile_definitions(input_test_bin PRIVATE MACH_IPC_COMPAT=0)

target_include_directories(input_test_bin PRIVATE
  ${_INT_OUT}
  ${CMAKE_SOURCE_DIR}/src/servers/char_server
  ${CMAKE_SOURCE_DIR}/src/lib/libcap
  ${CMAKE_SOURCE_DIR}/uapi
  ${CMAKE_SOURCE_DIR}/src/lib/libpthreads
  ${CMAKE_BINARY_DIR}/generated/include
  ${CMAKE_SOURCE_DIR}/src/mach_services/include
  ${UROS_ARCH_INCLUDE}
  ${CMAKE_SOURCE_DIR}/src/mach_kernel
  ${CMAKE_SOURCE_DIR}/include)

# --start-group for char_test's reason: libpthreads and libmach reach into
# each other, and libnetname's and libcap's stubs call libmach's mach_msg.
target_link_libraries(input_test_bin PRIVATE
  -Wl,--start-group
  libpthreads
  libnetname
  libcap
  libmach
  -Wl,--end-group)

target_link_options(input_test_bin PRIVATE
  ${UROS_ARCH_FLAGS} -static -nostdlib -nostartfiles
  -Wl,-e,__start_mach
  -Wl,-u,__start_mach
  -Wl,--build-id=none)

set_target_properties(input_test_bin PROPERTIES
  OUTPUT_NAME "input_test"
  RUNTIME_OUTPUT_DIRECTORY
    "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/sbin")

# The manifest, written to the export tree as char_test's is: without it
# cap_server refuses both capabilities, and the test says so and stops.
set(INPUTTEST_MANIFEST_SRC ${CMAKE_CURRENT_SOURCE_DIR}/input_test.manifest)
set(INPUTTEST_MANIFEST_OUT
  "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests/input_test.cmf")

add_custom_command(
  OUTPUT ${INPUTTEST_MANIFEST_OUT}
  COMMAND ${CMAKE_COMMAND} -E make_directory
          "${CMAKE_BINARY_DIR}/export/${EXPORT_PLATFORM}/${UROS_TARGET_ARCH}/user/manifests"
  COMMAND $<TARGET_FILE:mkmanifest> -o ${INPUTTEST_MANIFEST_OUT}
          ${INPUTTEST_MANIFEST_SRC}
  DEPENDS mkmanifest ${INPUTTEST_MANIFEST_SRC}
  COMMENT "mkmanifest: input_test.manifest -> input_test.cmf"
  VERBATIM
)

add_custom_target(input_test_manifest ALL DEPENDS ${INPUTTEST_MANIFEST_OUT})
add_dependencies(input_test_bin input_test_manifest)
