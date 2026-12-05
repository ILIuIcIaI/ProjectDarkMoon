# Writes the kit (the files listed in CMakeLists.txt that a game module is compiled from), its compile flags and the hash
# of the code generator's sources into a C++ source the program is built with (see src/core/arm/kit.h). Run by the build
# whenever one of these files changes:
#   cmake -DSRC=<src folder> -DFILES=<name,name,...> -DFLAGS=<flags> -DROOT=<source folder> -DGENERATOR=<name,name,...>
#         -DOUT=<file> -P embed_kit.cmake
# Line ends are kept as LF only, so the kit hash does not depend on how the files were checked out.
string(REPLACE "," ";" files "${FILES}")
string(REPEAT "0x..," 32 line)  # (CMake's regular expressions have no {n})
set(data "")
set(table "")
set(n 0)
foreach(name IN LISTS files)
  file(READ "${SRC}/${name}" hex HEX)
  string(REGEX REPLACE "(..)" "0x\\1," bytes "${hex}")
  string(REPLACE "0x0d,0x0a," "0x0a," bytes "${bytes}")
  string(LENGTH "${bytes}" length)
  math(EXPR size "${length} / 5")
  string(REGEX REPLACE "(${line})" "\\1\n" bytes "${bytes}")
  string(APPEND data "static const u8 k${n}[] = {\n${bytes}0};\n")
  string(APPEND table "    {\"${name}\", k${n}, ${size}},\n")
  math(EXPR n "${n} + 1")
endforeach()
# The generator's files are only hashed (names and contents), the program does not carry them.
string(REPLACE "," ";" generator "${GENERATOR}")
set(sources "")
foreach(name IN LISTS generator)
  file(READ "${ROOT}/${name}" hex HEX)
  string(REGEX REPLACE "(..)" "0x\\1," bytes "${hex}")
  string(REPLACE "0x0d,0x0a," "0x0a," bytes "${bytes}")
  string(APPEND sources "${name}:${bytes};")
endforeach()
string(SHA256 generatorHash "${sources}")
string(REPLACE "\\" "\\\\" flags "${FLAGS}")
string(REPLACE "\"" "\\\"" flags "${flags}")
file(WRITE "${OUT}" "// Made by tools/embed_kit.cmake from the kit files; do not edit.\n#include \"core/arm/kit.h\"\n\nnamespace arm::kitdata {\n\n"
     "${data}\nextern const KitFile kFiles[] = {\n${table}};\nextern const size_t kCount = ${n};\nextern const char kFlags[] = \"${flags}\";\n"
     "extern const char kGenerator[] = \"${generatorHash}\";\n\n"
     "}  // namespace arm::kitdata\n")
