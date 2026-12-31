# Copyright (c) 2026 KetiveeAI. All rights reserved.
# Licensed under KPL-2.0. See LICENSE file for details.
#
# Puts beside a Windows program what it needs and Windows does not have:
#   the DLLs it names, and those they name in turn (found by reading them, not from a
#   list: file names have versions in them, which the toolchain's updates change)
#   zoneinfo/, the tz database (MSYS2 package tzdata)
#
# cmake -DPROGRAM=<exe> -DTOOLCHAIN=<bin folder of the compiler> -DOBJDUMP=<objdump> -P windows_runtime.cmake

cmake_minimum_required(VERSION 3.21)

get_filename_component(FOLDER "${PROGRAM}" DIRECTORY)
get_filename_component(PREFIX "${TOOLCHAIN}" DIRECTORY)

set(CMAKE_GET_RUNTIME_DEPENDENCIES_PLATFORM "windows+pe")
set(CMAKE_GET_RUNTIME_DEPENDENCIES_TOOL "objdump")
set(CMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND "${OBJDUMP}")
file(GET_RUNTIME_DEPENDENCIES
    EXECUTABLES "${PROGRAM}"
    DIRECTORIES "${TOOLCHAIN}"
    RESOLVED_DEPENDENCIES_VAR NEEDED
    UNRESOLVED_DEPENDENCIES_VAR MISSING
    PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
    POST_EXCLUDE_REGEXES "[Ss][Yy][Ss][Tt][Ee][Mm]32"
)
foreach(DLL IN LISTS NEEDED)
    get_filename_component(NAME "${DLL}" NAME)
    # One already beside the program is found there first: take the toolchain's, which may be newer
    if(EXISTS "${TOOLCHAIN}/${NAME}")
        file(COPY_FILE "${TOOLCHAIN}/${NAME}" "${FOLDER}/${NAME}" ONLY_IF_DIFFERENT)
    endif()
endforeach()
if(MISSING)
    message(WARNING "The program will not start without these DLLs, which were not found: ${MISSING}")
endif()

if(EXISTS "${PREFIX}/share/zoneinfo/Asia/Kolkata")
    # Not posix/ (the same files again) and right/ (they count leap seconds)
    file(COPY "${PREFIX}/share/zoneinfo" DESTINATION "${FOLDER}"
        PATTERN "posix" EXCLUDE PATTERN "right" EXCLUDE)
else()
    message(WARNING "No tz database in ${PREFIX}/share/zoneinfo (MSYS2 package tzdata): "
                    "web pages will know no time zone but UTC")
endif()
