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

# v1.3.0 (SR-17 / SIZE-R8-01): size-first codegen for the huge generated
# Tree-sitter translation units. The parse tables themselves are additionally
# moved out of the image and lazily inflated (cmake/Dependencies.cmake); /O1 /Os
# /Gw /Gy keep the remaining lexer code and COMDAT data as small as possible.
# This is only applied to grammar translation units: the tree-sitter runtime and
# PCRE2 stay on their throughput-optimised defaults so parsing/search performance
# cannot regress (documented in docs/REMEDIATION-REPORT.md).
function(npide_mark_third_party_size target)
    npide_mark_third_party(${target})
    target_compile_options(${target} PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:/O1>
        $<$<NOT:$<CONFIG:Debug>>:/Os>
        $<$<NOT:$<CONFIG:Debug>>:/Gw>
        $<$<NOT:$<CONFIG:Debug>>:/Gy>)
endfunction()

# v1.4.1 (CORE-R10-01 / BR-91): size-first codegen for first-party modules whose
# hot paths are not wall-clock gated (UI, ACP, toolchain orchestration, security
# helpers, platform plumbing). The editor core / Tree-sitter runtime / intelligence
# stay on /O2 because npide_bench and the perf assertions gate them. /Gy keeps
# function-level COMDATs so the linker can discard unreferenced helpers.
function(npide_mark_size_first_party target)
    target_compile_options(${target} PRIVATE
        $<$<CONFIG:Release>:/O1>
        $<$<CONFIG:Release>:/Os>
        /Gy)
endfunction()
