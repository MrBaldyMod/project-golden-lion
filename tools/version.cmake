# cmake -DREPO=<dir> -DOUT=<file> -P version.cmake: writes OUT with MOHF_VERSION, the newest tag reachable from HEAD
# ("0.5.3"; "dev" without git or tags). Rewritten only when it changes, so a build relinks only at a new tag
find_package(Git QUIET)
set(VERSION "dev")
if(GIT_EXECUTABLE)
    execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --abbrev=0 WORKING_DIRECTORY "${REPO}"
                    OUTPUT_VARIABLE TAG OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE RESULT)
    if(RESULT EQUAL 0 AND TAG)
        string(REGEX REPLACE "^[vV]" "" VERSION "${TAG}")
    endif()
endif()
set(TEXT "#pragma once\n#define MOHF_VERSION \"${VERSION}\"\n")
if(EXISTS "${OUT}")
    file(READ "${OUT}" OLD)
endif()
if(NOT OLD STREQUAL TEXT)
    file(WRITE "${OUT}" "${TEXT}")
endif()
