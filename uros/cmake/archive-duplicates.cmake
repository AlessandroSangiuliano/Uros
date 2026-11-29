# Copyright (c) 2026 Alessandro Sangiuliano (Slex) <alex22_7@hotmail.com>
# SPDX-License-Identifier: MIT
#
# archive-duplicates.cmake -- refuse a static archive two of whose members
# define the same strong global (#1041).
#
# A reference into an archive is resolved by the archive's index, which names
# the first member that defines the symbol.  A second definition is then code
# no program runs, and a link that pulls its member for another of its names
# fails on the two.  Which copy runs is decided by the members' order, which
# is the files' names in alphabetical order: nobody's decision.  libmach.a
# held seven such pairs, string functions left beside their libsa_mach copies
# (#106), and a start-up file that defined its four globals again (#647).
#
# Strong means defined in text, data, bss, read-only data or as a common
# symbol: T, D, B, R, C.  A weak definition (W, V) is meant to be replaced.
# i386's __x86.get_pc_thunk.* are in COMDAT sections, which the linker merges,
# and are not counted.
#
#   cmake -DNM=<nm> -DARCHIVE=<lib.a> -P archive-duplicates.cmake

if(NOT NM OR NOT ARCHIVE)
  message(FATAL_ERROR "archive-duplicates: NM and ARCHIVE must be given")
endif()

execute_process(COMMAND ${NM} -A --defined-only ${ARCHIVE}
                OUTPUT_VARIABLE out ERROR_VARIABLE err RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "archive-duplicates: ${NM} on ${ARCHIVE} failed (${rc}): ${err}")
endif()

string(REPLACE "\n" ";" lines "${out}")
set(dups "")
set(n 0)
foreach(line IN LISTS lines)
  # <archive>:<member>:<address> <type> <name>
  if(NOT line MATCHES "^[^:]+:([^:]+):[0-9a-fA-F]* ([TDBRC]) (.+)$")
    continue()
  endif()
  set(member "${CMAKE_MATCH_1}")
  set(name "${CMAKE_MATCH_3}")
  if(name MATCHES "^__x86\\.get_pc_thunk\\.")
    continue()
  endif()
  math(EXPR n "${n} + 1")
  if(DEFINED "_ad_${name}")
    list(APPEND dups "${name} in ${_ad_${name}} and ${member}")
  else()
    set("_ad_${name}" "${member}")
  endif()
endforeach()

if(n EQUAL 0)
  message(FATAL_ERROR "archive-duplicates: no strong global read off ${ARCHIVE}: "
                      "the check would pass whatever the archive held")
endif()
if(dups)
  list(LENGTH dups k)
  list(JOIN dups "; " said)
  message(FATAL_ERROR "archive-duplicates: ${ARCHIVE} defines ${k} strong "
                      "global(s) in two members, and its index picks the first "
                      "for every program (#1041): ${said}")
endif()
