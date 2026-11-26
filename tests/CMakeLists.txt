# SPDX-License-Identifier: MIT
# Per-module test binaries so parallel development never blocks on another
# module's transitive link state. The v1.1.0 GUI milestone adds one dedicated
# npide_test_ui target (tests/ui/*.cpp) that links npide_ui on purpose for
# theme/DPI/panel-model regression (U5.1); the other targets stay UI-free.

set(NPIDE_TEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

# ASan test executables are linked against the MSVC dynamic ASan runtime
# (clang_rt.asan_dynamic-x86_64.dll). Copy that DLL next to every test binary so
# the suite never depends on an IDE developer prompt PATH and never triggers the
# Windows "missing DLL" modal error dialog.
function(npide_copy_asan_runtime target)
    if(NOT NPIDE_ENABLE_ASAN)
        return()
    endif()
    get_filename_component(_compiler_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set(_asan_dll "${_compiler_dir}/clang_rt.asan_dynamic-x86_64.dll")
    if(EXISTS "${_asan_dll}")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${_asan_dll}" "$<TARGET_FILE_DIR:${target}>"
            COMMENT "Copying AddressSanitizer runtime next to ${target}"
            VERBATIM)
    endif()
endfunction()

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
    npide_copy_asan_runtime(${target})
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

# v1.3.0 (SR-17 / RAC-51): compressed grammar-table pipeline. Kept as its own
# binary so first-use inflate latency is measured in a fresh process where no
# grammar has been requested yet.
npide_test_exe(npide_test_tables
    PATTERNS "${NPIDE_TEST_DIR}/tables/*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel)
# v1.4.0 (SR-19 / RAC-61): dedicated binary so the first table load for a grammar
# really races across threads (the other binary already loaded every grammar).
npide_test_exe(npide_test_tables_concurrency
    PATTERNS "${NPIDE_TEST_DIR}/tables_concurrency/*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel)
if(TARGET npide_test_tables_concurrency AND NPIDE_GRAMMAR_COMPRESS)
    target_compile_definitions(npide_test_tables_concurrency PRIVATE NPIDE_GRAMMAR_TABLES_COMPRESSED=1)
endif()

if(TARGET npide_test_tables AND NPIDE_GRAMMAR_COMPRESS)
    # The lazy-inflate assertions only hold for the compressed pipeline; a
    # -DNPIDE_GRAMMAR_COMPRESS=OFF build embeds the tables directly.
    target_compile_definitions(npide_test_tables PRIVATE NPIDE_GRAMMAR_TABLES_COMPRESSED=1)
endif()

npide_test_exe(npide_test_toolchain
    PATTERNS "${NPIDE_TEST_DIR}/unit/toolchain_*.cpp"
    LIBS npide_core npide_security npide_platform npide_toolchain)

# v1.1.0 GUI visual-system regression (U5.1): theme v2 token/contrast/clamp,
# PointsToDip DPI math and BuildPanel model logic. This is the one test target
# that links npide_ui explicitly (the v1.1.0 GUI milestone requests it); all
# other unit targets remain UI-free.
npide_test_exe(npide_test_ui
    PATTERNS "${NPIDE_TEST_DIR}/ui/*.cpp"
    LIBS npide_ui npide_editor npide_intel npide_toolchain
         d2d1 dwrite dwmapi uxtheme comctl32 user32 gdi32 ole32 shcore imm32 shlwapi)

npide_test_exe(npide_fuzz_smoke
    PATTERNS "${NPIDE_TEST_DIR}/fuzz/*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain)

npide_test_exe(npide_bench
    PATTERNS "${NPIDE_TEST_DIR}/bench/*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain)

# v1.4.0 (SR-22 / ACP-R9-01): Agent Client Protocol tests (NDJSON stdio, zero
# network). Links the new non-UI npide_acp module plus the toolchain services the
# server mode exposes.
npide_test_exe(npide_test_acp
    PATTERNS "${NPIDE_TEST_DIR}/unit/acp_*.cpp"
    LIBS npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain npide_acp)

# Minimal scripted LSP server used to validate the JSON-RPC client end-to-end
# without requiring clangd/lua-language-server to be installed on the host.
if(EXISTS "${NPIDE_TEST_DIR}/mock/mock_lsp_server.cpp")
    add_executable(npide_mock_lsp_server "${NPIDE_TEST_DIR}/mock/mock_lsp_server.cpp")
    npide_apply_defaults(npide_mock_lsp_server)
    npide_apply_security_flags(npide_mock_lsp_server)
    target_include_directories(npide_mock_lsp_server PRIVATE "${NPIDE_SRC}")
    npide_copy_asan_runtime(npide_mock_lsp_server)
    add_test(NAME npide_mock_lsp_server COMMAND npide_mock_lsp_server --self-test)
endif()

# v1.4.0 (SR-22): scripted ACP agent used to validate the client/server end-to-end
# without installing a real coding agent.
if(EXISTS "${NPIDE_TEST_DIR}/mock/mock_acp_agent.cpp")
    add_executable(npide_mock_acp_agent "${NPIDE_TEST_DIR}/mock/mock_acp_agent.cpp")
    npide_apply_defaults(npide_mock_acp_agent)
    npide_apply_security_flags(npide_mock_acp_agent)
    target_include_directories(npide_mock_acp_agent PRIVATE "${NPIDE_SRC}")
    target_link_libraries(npide_mock_acp_agent PRIVATE npide_acp npide_core npide_security npide_platform)
    npide_copy_asan_runtime(npide_mock_acp_agent)
    add_test(NAME npide_mock_acp_agent COMMAND npide_mock_acp_agent --self-test)
endif()

# v1.4.3 (EXT-AGENT-01 / SR-32 / RAC-99): scripted live-agent pipe client used by
# the --acp-attach E2E and the bridge self-test.
if(EXISTS "${NPIDE_TEST_DIR}/mock/mock_live_agent_client.cpp")
    add_executable(npide_mock_live_agent_client "${NPIDE_TEST_DIR}/mock/mock_live_agent_client.cpp")
    npide_apply_defaults(npide_mock_live_agent_client)
    npide_apply_security_flags(npide_mock_live_agent_client)
    target_include_directories(npide_mock_live_agent_client PRIVATE "${NPIDE_SRC}")
    target_link_libraries(npide_mock_live_agent_client PRIVATE npide_acp npide_core npide_security npide_platform)
    npide_copy_asan_runtime(npide_mock_live_agent_client)
    add_test(NAME npide_mock_live_agent_client COMMAND npide_mock_live_agent_client --self-test)
endif()
