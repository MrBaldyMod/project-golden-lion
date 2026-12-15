# Medal of Honor: Frontline (original Xbox), statically recompiled

cmake_minimum_required(VERSION 3.25)
project(mohf LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# the SDK: sdk/ here, two folders up inside the SDK's templates, a checkout beside this repository, else downloaded
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/sdk)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../..)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../XboxXBE-Recomp/cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../XboxXBE-Recomp)
else()
    include(FetchContent)
    FetchContent_Declare(xbe_sdk GIT_REPOSITORY https://github.com/TGP482/XboxXBE-Recomp.git GIT_TAG main)
    FetchContent_MakeAvailable(xbe_sdk)
    set(SDK ${xbe_sdk_SOURCE_DIR})
endif()
include(${SDK}/cmake/XbeRecomp.cmake)

file(GLOB XBE_HOST_SOURCES CONFIGURE_DEPENDS src/*/*.cpp)
list(FILTER XBE_HOST_SOURCES EXCLUDE REGEX "/src/game/")
# local dev tools (overlays, counters): src/dev/ is git-ignored and built only with MOHF_DEV, which the local dev
# preset (CMakeUserPresets.json) sets; release.bat refuses to package a build that has it
option(MOHF_DEV "Build the local dev tools in src/dev/ into the executable" OFF)
list(FILTER XBE_HOST_SOURCES EXCLUDE REGEX "/src/dev/")

# partitions as xbe_symbols wrote them into config/game.toml
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS config/game.toml)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/config/game.toml)
    file(STRINGS config/game.toml GAME_PARTITIONS REGEX "^partitions *=")
    string(REGEX MATCH "[0-9]+" GAME_PARTITIONS "${GAME_PARTITIONS}")
endif()
# no config yet: build.bat writes it with xbe_symbols, the change reconfigures
if(NOT GAME_PARTITIONS)
    set(GAME_PARTITIONS 8)
endif()

# target name = GAME_EXE in build.bat, xbe = GAME_XBE
add_xbe_image(MOHF DEFAULT.XBE game.toml ${GAME_PARTITIONS} game)
# the exe records only the PDB's file name, not the build machine's path to it
target_link_options(MOHF PRIVATE "-Wl,/pdbaltpath:%_PDB%")

if(MOHF_DEV)
    file(GLOB DEV_SOURCES CONFIGURE_DEPENDS src/dev/*.cpp)
    if(NOT DEV_SOURCES)
        message(FATAL_ERROR "MOHF_DEV is on, but src/dev/ has no sources")
    endif()
    target_sources(MOHF PRIVATE ${DEV_SOURCES})
    target_compile_definitions(MOHF PRIVATE MOHF_DEV=1)
    # function names in the PDB for the profiler (XBE_PERF, F6); the executable's code is unchanged
    target_compile_options(MOHF PRIVATE -gline-tables-only -gcodeview)
endif()

# settings: src/common/settings.default.toml is embedded in the executable (kDefaultSettings, settings_default.h),
# which writes it out when no settings.toml is beside it, and copied there after a build unless one already is
set(SETTINGS_DEFAULT ${CMAKE_CURRENT_SOURCE_DIR}/src/common/settings.default.toml)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SETTINGS_DEFAULT})
file(READ ${SETTINGS_DEFAULT} SETTINGS_TEXT)
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated_include/settings_default.h
     CONTENT "#pragma once\ninline constexpr char kDefaultSettings[] = R\"toml(${SETTINGS_TEXT})toml\";\n" @ONLY)
target_include_directories(MOHF PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated_include)

# SMAA (third_party/smaa, MIT): its shader embedded as bytes (kSmaaHlsl, smaa_hlsl.h; too long for one string
# literal), its lookup textures included by src/common/smaa.cpp
set(SMAA_HLSL ${CMAKE_CURRENT_SOURCE_DIR}/third_party/smaa/SMAA.hlsl)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SMAA_HLSL})
file(READ ${SMAA_HLSL} SMAA_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," SMAA_HEX "${SMAA_HEX}")
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/generated_include/smaa_hlsl.h
     CONTENT "#pragma once\ninline constexpr unsigned char kSmaaHlsl[] = {${SMAA_HEX}0};\n" @ONLY)
target_include_directories(MOHF PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/smaa)
add_custom_command(TARGET MOHF POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DSRC=${SETTINGS_DEFAULT} -DDST=$<TARGET_FILE_DIR:MOHF>/settings.toml
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/copy_if_missing.cmake
    VERBATIM)

# the version shown on the PC options page: the newest git tag, checked at every build (tools/version.cmake)
add_custom_target(mohf_version
    COMMAND ${CMAKE_COMMAND} -DREPO=${CMAKE_CURRENT_SOURCE_DIR}
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/generated_include/mohf_version.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/version.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/generated_include/mohf_version.h
    VERBATIM)
add_dependencies(MOHF mohf_version)
