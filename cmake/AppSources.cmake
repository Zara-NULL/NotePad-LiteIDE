# SPDX-License-Identifier: MIT
# Shared helper: discovers application sources (used by the exe target).
function(npide_glob_app_src out_var)
    file(GLOB_RECURSE files CONFIGURE_DEPENDS "${NPIDE_SRC}/app/*.cpp" "${NPIDE_SRC}/app/*.hpp")
    set(${out_var} ${files} PARENT_SCOPE)
endfunction()
