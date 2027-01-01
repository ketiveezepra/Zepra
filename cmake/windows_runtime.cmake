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

# (file(GET_RUNTIME_DEPENDENCIES) looks beside the program and in System32 before the
# toolchain: it would read last build's copies, and leave out a DLL this machine happens to have)
set(TODO "${PROGRAM}")
set(SEEN "")
set(MISSING "")
while(TODO)
    list(POP_FRONT TODO FILE)
    execute_process(COMMAND "${OBJDUMP}" -p "${FILE}" OUTPUT_VARIABLE TEXT RESULT_VARIABLE STATUS)
    if(NOT STATUS EQUAL 0)
        message(FATAL_ERROR "${OBJDUMP} could not read ${FILE}")
    endif()
    string(REGEX MATCHALL "DLL Name: [^\r\n]+" LINES "${TEXT}")
    foreach(LINE IN LISTS LINES)
        string(REPLACE "DLL Name: " "" NAME "${LINE}")
        string(STRIP "${NAME}" NAME)
        string(TOLOWER "${NAME}" KEY)
        # Parts of Windows; opengl32 is the graphics driver's, also where MSYS2 has Mesa's
        if(KEY IN_LIST SEEN OR KEY MATCHES "^(api|ext)-ms-" OR KEY STREQUAL "opengl32.dll")
            continue()
        endif()
        list(APPEND SEEN "${KEY}")
        if(EXISTS "${TOOLCHAIN}/${NAME}")
            file(COPY_FILE "${TOOLCHAIN}/${NAME}" "${FOLDER}/${NAME}" ONLY_IF_DIFFERENT)
            list(APPEND TODO "${TOOLCHAIN}/${NAME}")
        elseif(NOT EXISTS "$ENV{SystemRoot}/System32/${NAME}")
            list(APPEND MISSING "${NAME}")
        endif()
    endforeach()
endwhile()
if(MISSING)
    message(WARNING "The program will not start without these DLLs, which were not found: ${MISSING}. "
                    "Install them, delete ${PROGRAM} and build again")
endif()

if(EXISTS "${PREFIX}/share/zoneinfo/Asia/Kolkata")
    # Not posix/ (the same files again) and right/ (they count leap seconds)
    file(COPY "${PREFIX}/share/zoneinfo" DESTINATION "${FOLDER}"
        PATTERN "posix" EXCLUDE PATTERN "right" EXCLUDE)
else()
    message(WARNING "No tz database in ${PREFIX}/share/zoneinfo (MSYS2 package tzdata): "
                    "web pages will know no time zone but UTC. Install it, delete ${PROGRAM} and build again")
endif()
