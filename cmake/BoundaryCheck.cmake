# SPDX-License-Identifier: MIT
# NFR-09 / physical architecture rule: the non-UI layers must never include UI
# or drawing headers. Fails the configure step when the rule is violated.

set(_NPIDE_NON_UI_DIRS
    "${NPIDE_SRC}/core"
    "${NPIDE_SRC}/security"
    "${NPIDE_SRC}/editor"
    "${NPIDE_SRC}/intelligence"
    "${NPIDE_SRC}/toolchain"
    "${NPIDE_SRC}/acp")

set(_NPIDE_FORBIDDEN_HEADERS
    "d2d1.h" "d2d1_1.h" "d2d1_3.h" "dwrite.h" "dwrite_1.h" "dwrite_2.h" "dwrite_3.h"
    "dwmapi.h" "uxtheme.h" "commctrl.h" "ui/" "ui\\"
    "windowsx.h" "imm.h")

set(_violations "")
foreach(dir IN LISTS _NPIDE_NON_UI_DIRS)
    if(NOT IS_DIRECTORY "${dir}")
        continue()
    endif()
    file(GLOB_RECURSE _hdr "${dir}/*.hpp" "${dir}/*.cpp" "${dir}/*.h")
    foreach(f IN LISTS _hdr)
        file(READ "${f}" _content)
        foreach(h IN LISTS _NPIDE_FORBIDDEN_HEADERS)
            string(FIND "${_content}" "#include <${h}" _found_a)
            string(FIND "${_content}" "#include \"${h}" _found_b)
            if(_found_a GREATER_EQUAL 0 OR _found_b GREATER_EQUAL 0)
                get_filename_component(_rel "${f}" NAME)
                list(APPEND _violations "${_rel}: ${h}")
            endif()
        endforeach()
    endforeach()
endforeach()

if(_violations)
    message(FATAL_ERROR
        "NFR-09 architectural boundary violation (non-UI layer includes UI/drawing headers):\n  "
        ${_violations})
endif()
message(STATUS "NFR-09 boundary check: non-UI layers clean")
