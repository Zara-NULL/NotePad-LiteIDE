# SPDX-License-Identifier: MIT
# Shared compiler / linker policy for every first-party target.
# NFR-05: C++20, /W4, /GS, /guard:cf, /DYNAMICBASE, /NXCOMPAT, /sdl.

function(npide_apply_defaults target)
    target_compile_options(${target} PRIVATE
        /utf-8
        /W4
        /permissive-
        /Zc:__cplusplus
        /Zc:preprocessor
        /EHsc
        /MP
        /wd4100 # unreferenced formal parameter (interface stubs)
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:RelWithDebInfo>:/O2>
        $<$<CONFIG:Release>:/GL>
        $<$<CONFIG:Release>:/Gw>
        $<$<CONFIG:Debug>:/Od>
        $<$<CONFIG:Debug>:/RTC1>
        $<$<OR:$<CONFIG:Debug>,$<CONFIG:RelWithDebInfo>>:/Zi>
    )
    target_compile_definitions(${target} PRIVATE
        UNICODE _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        NPIDE_VERSION_STRING="${PROJECT_VERSION}"
    )
    if(NPIDE_ENABLE_ASAN)
        target_compile_options(${target} PRIVATE /fsanitize=address /Zi)
    endif()
endfunction()

# Security hardening: applies to Release and RelWithDebInfo (RED-12).
function(npide_apply_security_flags target)
    target_compile_options(${target} PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:/GS>
        /guard:cf
        $<$<NOT:$<CONFIG:Debug>>:/sdl>
        $<$<NOT:$<CONFIG:Debug>>:/Qspectre>
    )
    target_link_options(${target} PRIVATE
        /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA
        $<$<NOT:$<CONFIG:Debug>>:/guard:cf>
        $<$<NOT:$<CONFIG:Debug>>:/OPT:REF>
        $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>
    )
    if(NPIDE_ENABLE_LTO)
        target_link_options(${target} PRIVATE
            $<$<CONFIG:Release>:/LTCG>
            $<$<CONFIG:Release>:/OPT:LBR>)
    endif()
    if(NPIDE_ENABLE_ASAN)
        target_compile_options(${target} PRIVATE /fsanitize=address)
        target_link_options(${target} PRIVATE /INFERASANLIBS)
    endif()
endfunction()

# Third-party targets: silence warnings, never fail our /W4 gate on them.
function(npide_mark_third_party target)
    target_compile_options(${target} PRIVATE /w /utf-8)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
endfunction()
