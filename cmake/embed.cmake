# Writes INPUT as a C array named NAME into OUTPUT, with NAME_len beside it.
# Run as a script (cmake -P) so the array is rebuilt when INPUT changes.
file(READ "${INPUT}" hex HEX)
string(LENGTH "${hex}" hex_len)
math(EXPR len "${hex_len} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
# TERMINATE: a NUL after the bytes, so a text file can be read as a C string.
if(TERMINATE)
  string(APPEND bytes "0x00,")
endif()
file(WRITE "${OUTPUT}"
  "/* Generated from ${INPUT}; do not edit. */\n"
  "const unsigned char ${NAME}[] = {${bytes}};\n"
  "const unsigned int ${NAME}_len = ${len};\n")
