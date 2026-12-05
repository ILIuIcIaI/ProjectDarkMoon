cmake_minimum_required(VERSION 3.20)
project(ProjectDarkMoon LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The core (cartridge, crypto, layout, later the recompiled code and the 3DS services) has no
# Windows dependency, so it can move to other systems. The shell is the Windows program around it.
file(GLOB_RECURSE GM_CORE CONFIGURE_DEPENDS src/core/*.cpp)
file(GLOB_RECURSE GM_SHELL CONFIGURE_DEPENDS src/shell/*.cpp)
# (module.cpp goes into the game modules only, see the kit below; the builder uses the recompiler, see gmbuilder.)
list(FILTER GM_CORE EXCLUDE REGEX "/src/core/arm/module\\.cpp$")
list(FILTER GM_CORE EXCLUDE REGEX "/src/core/build/")

# The kit: what a game module (the game's code compiled into a DLL on the player's PC, see src/core/arm/module.h) is
# compiled from besides the generated code: every header that code includes, directly or not, and module.cpp; and the
# flags the generated code is compiled with. The program carries them (src/core/arm/kit.h), so a change to any of them
# makes the program build every player's module again.
set(GM_KIT common.h core/arm/cpu.h core/arm/decoder.h core/arm/engine.h core/arm/interpreter.h core/arm/module.h
    core/arm/module.cpp core/arm/rt.h core/memory.h core/patches.h)
# The code generator: the recompiler's sources that decide what the generated code is. The program does not carry them,
# but their hash is part of the kit's, so a change to the generator also makes every player's module be built again.
set(GM_GENERATOR tools/recomp/analyze.h tools/recomp/analyze.cpp tools/recomp/codegen.h tools/recomp/codegen.cpp
    tools/recomp/known_entries.cpp src/core/arm/decoder.cpp src/core/patches.cpp)
set(GM_MODULE_FLAGS "-std=gnu++20 -O1 -DNDEBUG -w -fno-strict-aliasing -fwrapv -ffp-contract=off -DGM_GAME_MODULE")
list(TRANSFORM GM_KIT PREPEND "${CMAKE_SOURCE_DIR}/src/" OUTPUT_VARIABLE GM_KIT_PATHS)
string(JOIN "," GM_KIT_LIST ${GM_KIT})
string(JOIN "," GM_GENERATOR_LIST ${GM_GENERATOR})
add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/kit_files.cpp"
  COMMAND "${CMAKE_COMMAND}" "-DSRC=${CMAKE_SOURCE_DIR}/src" "-DFILES=${GM_KIT_LIST}" "-DFLAGS=${GM_MODULE_FLAGS}"
          "-DROOT=${CMAKE_SOURCE_DIR}" "-DGENERATOR=${GM_GENERATOR_LIST}"
          "-DOUT=${CMAKE_BINARY_DIR}/kit_files.cpp" -P "${CMAKE_SOURCE_DIR}/tools/embed_kit.cmake"
  DEPENDS ${GM_KIT_PATHS} ${GM_GENERATOR} tools/embed_kit.cmake
  VERBATIM)

add_library(gmcore STATIC ${GM_CORE} src/common.cpp "${CMAKE_BINARY_DIR}/kit_files.cpp")
target_include_directories(gmcore PUBLIC src)
if(WIN32)
  target_link_libraries(gmcore PUBLIC d3d11 dxgi d3dcompiler)
endif()
target_compile_options(gmcore PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fno-strict-aliasing -fwrapv -ffp-contract=off)

# The recompiler: finds the game's functions and turns them into C++ (for gmrecomp, and for the program and gmrun,
# which build the game module with it).
add_library(gmrecompiler STATIC tools/recomp/analyze.cpp tools/recomp/codegen.cpp tools/recomp/known_entries.cpp)
target_include_directories(gmrecompiler PUBLIC tools/recomp)
target_link_libraries(gmrecompiler PUBLIC gmcore)
target_compile_options(gmrecompiler PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv -ffp-contract=off)

# The builder: makes the game module on the player's PC with the recompiler and the compiler in toolchain/.
add_library(gmbuilder STATIC src/core/build/builder.cpp)
target_link_libraries(gmbuilder PUBLIC gmrecompiler)
target_compile_definitions(gmbuilder PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_compile_options(gmbuilder PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv -ffp-contract=off)

add_executable(ProjectDarkMoon WIN32 ${GM_SHELL} res/app.rc)
# The resource compiler reads the manifest and the icon itself, so no dependency file names them: without this, Ninja
# would not rebuild the resource when only one of them changes.
set_source_files_properties(res/app.rc PROPERTIES
  OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/res/app.manifest;${CMAKE_SOURCE_DIR}/res/projectdarkmoon.ico")
target_link_libraries(ProjectDarkMoon PRIVATE gmbuilder gmcore)
target_compile_definitions(ProjectDarkMoon PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_compile_definitions(gmcore PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_compile_options(ProjectDarkMoon PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fno-strict-aliasing -fwrapv -ffp-contract=off)
target_link_options(ProjectDarkMoon PRIVATE -static -municode)
target_link_libraries(ProjectDarkMoon PRIVATE d3d11 dxgi d3dcompiler comctl32 comdlg32 winmm gdi32 user32 shell32 ole32 advapi32 xinput9_1_0 dwmapi)

# The recompiler on the command line, a tool for building the port, not part of what users run.
add_executable(gmrecomp tools/recomp/main.cpp)
target_link_libraries(gmrecomp PRIVATE gmrecompiler)
target_compile_options(gmrecomp PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv -ffp-contract=off)
target_link_options(gmrecomp PRIVATE -static)

# Checks the ARM decoder against llvm-objdump listings of the game code (see the file for how to make them).
add_executable(gmdecodecheck tools/recomp/check_decoder.cpp)
target_link_libraries(gmdecodecheck PRIVATE gmcore)
target_compile_options(gmdecodecheck PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv -ffp-contract=off)
target_link_options(gmdecodecheck PRIVATE -static)

# Runs the game without a window, for testing the kernel, the services and the CPU.
add_executable(gmrun tools/run/main.cpp tools/run/profiler.cpp)
target_link_libraries(gmrun PRIVATE gmbuilder gmcore)
target_compile_options(gmrun PRIVATE -Wall -Wextra -Wno-unused-parameter -fno-strict-aliasing -fwrapv -ffp-contract=off)
target_link_options(gmrun PRIVATE -static -municode)

# Compiles an HLSL file with Direct3D's compiler (for testing the vertex shader translation).
add_executable(gmfxc tools/fxc/main.cpp)
target_link_libraries(gmfxc PRIVATE d3dcompiler)
target_link_options(gmfxc PRIVATE -static)
