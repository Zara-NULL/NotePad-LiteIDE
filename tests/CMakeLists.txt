# SPDX-License-Identifier: MIT
# Per-module test binaries so parallel development never blocks on another
# module's transitive link state. Unit tests never link npide_ui (NFR-09).

set(NPIDE_TEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(NPIDE_TEST_MAIN "${NPIDE_TEST_DIR}/unit/test_main.cpp")

function(npide_test_exe target)
    cmake_parse_arguments(ARG "" "" "PATTERNS;LIBS" ${ARGN})
    set(srcs "")
    foreach(pattern IN LISTS ARG_PATTERNS)
        file(GLOB_RECURSE matched CONFIGURE_DEPENDS "${pattern}")
        list(APPEND srcs ${matched})
    endforeach()
    if(NOT srcs)
        message(STATUS "test target ${target}: no test sources yet (skipped)")
        return()
    endif()
    add_executable(${target} ${srcs} ${NPIDE_TEST_MAIN})
    npide_apply_defaults(${target})
    npide_apply_security_flags(${target})
    target_link_libraries(${target} PRIVATE ${ARG_LIBS} npide_catch2)
    target_include_directories(${target} PRIVATE "${NPIDE_SRC}")
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES TIMEOUT 900)
endfunction()

npide_test_exe(npide_test_core
    PATTERNS "${NPIDE_TEST_DIR}/unit/core_*.cpp" "${NPIDE_TEST_DIR}/unit/platform_*.cpp"
    LIBS npide_core npide_security npide_platform)

npide_test_exe(npide_test_security
    PATTERNS "${NPIDE_TEST_DIR}/unit/sec_*.cpp" "${NPIDE_TEST_DIR}/security/*.cpp"
    LIBS npide_core npide_security npide_platform)

npide_test_exe(npide_test_editor
    PATTERNS "${NPIDE_TEST_DIR}/unit/editor_*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor)

npide_test_exe(npide_test_intel
    PATTERNS "${NPIDE_TEST_DIR}/unit/intel_*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel)

npide_test_exe(npide_test_toolchain
    PATTERNS "${NPIDE_TEST_DIR}/unit/toolchain_*.cpp"
    LIBS npide_core npide_security npide_platform npide_toolchain)

npide_test_exe(npide_fuzz_smoke
    PATTERNS "${NPIDE_TEST_DIR}/fuzz/*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain)

npide_test_exe(npide_bench
    PATTERNS "${NPIDE_TEST_DIR}/bench/*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain)

# Minimal scripted LSP server used to validate the JSON-RPC client end-to-end
# without requiring clangd/lua-language-server to be installed on the host.
if(EXISTS "${NPIDE_TEST_DIR}/mock/mock_lsp_server.cpp")
    add_executable(npide_mock_lsp_server "${NPIDE_TEST_DIR}/mock/mock_lsp_server.cpp")
    npide_apply_defaults(npide_mock_lsp_server)
    npide_apply_security_flags(npide_mock_lsp_server)
    target_include_directories(npide_mock_lsp_server PRIVATE "${NPIDE_SRC}")
    add_test(NAME npide_mock_lsp_server COMMAND npide_mock_lsp_server --self-test)
endif()
