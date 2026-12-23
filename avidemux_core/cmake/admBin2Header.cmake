# Convert a binary file (SPIR-V) into a C header holding a uint32_t array.
# Usage: cmake -DIN=<file.spv> -DOUT=<file.h> -DNAME=<identifier> -P admBin2Header.cmake
FILE(READ "${IN}" _hex HEX)
STRING(LENGTH "${_hex}" _len)
MATH(EXPR _rem "${_len} % 8")
IF(NOT _rem EQUAL 0)
  MESSAGE(FATAL_ERROR "${IN}: size is not a multiple of 4 bytes")
ENDIF()
# Group into 4-byte little-endian words: aabbccdd -> 0xddccbbaa
STRING(REGEX REPLACE "([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])" "0x\\4\\3\\2\\1," _words "${_hex}")
# Line breaks every 8 words (CMake regex has no {n} quantifier)
SET(_w "0x[0-9a-f]+,")
STRING(REGEX REPLACE "(${_w}${_w}${_w}${_w}${_w}${_w}${_w}${_w})" "\\1\n" _words "${_words}")
FILE(WRITE "${OUT}" "// Generated from ${IN}, do not edit\n#pragma once\n#include <stdint.h>\n#include <stddef.h>\nstatic const uint32_t ${NAME}[] = {\n${_words}\n};\nstatic const size_t ${NAME}_size = sizeof(${NAME});\n")
