# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT

# partitions_test -- a disk's table of partitions, read on the build machine (#967).
#
# A HOST test, as chora_drives_test is: libdriver's partitions.c is pure, and the tables
# that a boot cannot show, those that somebody wrote to be believed, are written here.  It
# opts out of the tree-wide -ffreestanding as that one does.
#
# Built twice, once per ABI: the numbers of a table are of 64 bits, and what they are
# compared with is not always.  scripts/partitions-check.py builds it again with the
# sanitizers, and puts the reader beside sfdisk.
get_directory_property(_uros_dir_opts COMPILE_OPTIONS)
list(REMOVE_ITEM _uros_dir_opts -ffreestanding)
set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_uros_dir_opts}")

foreach(abi 32 64)
  add_executable(partitions_test_m${abi}
    partitions_test.c
    ${CMAKE_SOURCE_DIR}/src/lib/libdriver/partitions.c
  )
  target_compile_options(partitions_test_m${abi} PRIVATE -std=gnu11 -Wall -Wextra -m${abi})
  target_compile_definitions(partitions_test_m${abi} PRIVATE _FILE_OFFSET_BITS=64)
  target_link_options(partitions_test_m${abi} PRIVATE -m${abi})
  target_include_directories(partitions_test_m${abi} PRIVATE
    ${CMAKE_SOURCE_DIR}/src/lib/libdriver
  )
  set_target_properties(partitions_test_m${abi} PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
  )
  add_test(NAME partitions_m${abi}
           COMMAND $<TARGET_FILE:partitions_test_m${abi}>)
endforeach()

add_test(NAME partitions_beside_sfdisk
         COMMAND python3 ${CMAKE_SOURCE_DIR}/../scripts/partitions-check.py)
set_tests_properties(partitions_beside_sfdisk PROPERTIES SKIP_RETURN_CODE 2)
