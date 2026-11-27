cmake_minimum_required(VERSION 3.24)

# Third-party projects vendored under third_party/ may declare older minimums.
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)

project(NotePadLiteIDE
    VERSION 1.4.5
    DESCRIPTION "NotePad-LiteIDE - lightweight native IDE for Windows"
    LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

if(NOT CMAKE_MSVC_RUNTIME_LIBRARY)
    # NFR-07: static CRT (/MT) so no VC++ Redistributable is required.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(NPIDE_BUILD_TESTS "Build unit / security / bench test targets" ON)
option(NPIDE_ENABLE_ASAN "Enable AddressSanitizer (test configurations)" OFF)
option(NPIDE_ENABLE_LTO "Enable /GL + /LTCG for Release targets" ON)
option(NPIDE_GRAMMAR_P1 "Build the optional P1 grammar set (python/go/c-sharp/bash/rust/js/ts/yaml/toml)" ON)
option(NPIDE_GRAMMAR_COMPRESS
    "v1.3.0 SR-17: keep Tree-sitter parse tables compressed in the image and inflate them on first use (needs Python 3)"
    ON)
option(NPIDE_STANDALONE_EMBED_ONLY
    "Strict single-exe product: themes/grammars must be embedded, external themes/ ignored"
    OFF)

set(NPIDE_SRC "${PROJECT_SOURCE_DIR}/src")
set(NPIDE_RES "${PROJECT_SOURCE_DIR}/resources")

include(cmake/CompilerOptions.cmake)
include(cmake/AppSources.cmake)
include(cmake/Dependencies.cmake)

# Every module gets:
#   ${name}_obj : OBJECT library  -> `cmake --build ... --target ${name}_obj`
#                 compiles ONLY that module (fast parallel iteration).
#   ${name}     : STATIC library exported to dependent modules.
function(npide_module name dir)
    file(GLOB_RECURSE srcs CONFIGURE_DEPENDS "${dir}/*.cpp")
    if(NOT srcs)
        # Keep configure working while a module is being written in parallel.
        set(dummy "${CMAKE_BINARY_DIR}/generated/empty_${name}.cpp")
        file(WRITE "${dummy}" "// placeholder translation unit for an in-progress module\n")
        set(srcs "${dummy}")
    endif()
    add_library(${name}_obj OBJECT ${srcs})
    npide_apply_defaults(${name}_obj)
    npide_apply_security_flags(${name}_obj)
    target_include_directories(${name}_obj PUBLIC "${NPIDE_SRC}")
    add_library(${name} STATIC $<TARGET_OBJECTS:${name}_obj>)
    target_include_directories(${name} PUBLIC "${NPIDE_SRC}")
endfunction()

# ---------------------------------------------------------------- core layer
npide_module(npide_core "${NPIDE_SRC}/core")
target_link_libraries(npide_core_obj PUBLIC npide_json)
target_link_libraries(npide_core PUBLIC npide_json)

# ------------------------------------------------------------ security layer
npide_module(npide_security "${NPIDE_SRC}/security")
npide_mark_size_first_party(npide_security_obj)
npide_mark_size_first_party(npide_security)
target_link_libraries(npide_security_obj PUBLIC npide_core PRIVATE advapi32 shell32 ole32)
target_link_libraries(npide_security PUBLIC npide_core PRIVATE advapi32 shell32 ole32)

# ------------------------------------------------------------ platform layer
npide_module(npide_platform "${NPIDE_SRC}/platform")
npide_mark_size_first_party(npide_platform_obj)
npide_mark_size_first_party(npide_platform)
target_link_libraries(npide_platform_obj PUBLIC npide_core npide_security
    PRIVATE advapi32 shell32 ole32 user32 imm32 shlwapi)
target_link_libraries(npide_platform PUBLIC npide_core npide_security
    PRIVATE advapi32 shell32 ole32 user32 imm32 shlwapi)

# -------------------------------------------------------------- editor layer
npide_module(npide_editor "${NPIDE_SRC}/editor")
target_link_libraries(npide_editor_obj PUBLIC npide_core npide_platform PRIVATE npide_pcre2)
target_link_libraries(npide_editor PUBLIC npide_core npide_platform PRIVATE npide_pcre2)

# --------------------------------------------------------- intelligence layer
npide_module(npide_intel "${NPIDE_SRC}/intelligence")
target_link_libraries(npide_intel_obj
    PUBLIC npide_core npide_editor npide_security npide_platform npide_grammars npide_treesitter
    PRIVATE npide_json npide_pcre2)
target_link_libraries(npide_intel
    PUBLIC npide_core npide_editor npide_security npide_platform npide_grammars npide_treesitter
    PRIVATE npide_json npide_pcre2)

# Embedded tree-sitter queries (single-exe build stays self contained).
include(cmake/GenerateQueries.cmake)
npide_generate_queries("${NPIDE_GRAMMAR_DIR}" "${CMAKE_BINARY_DIR}/generated")
target_sources(npide_intel_obj PRIVATE "${CMAKE_BINARY_DIR}/generated/npide_generated_queries.cpp")
target_include_directories(npide_intel_obj PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_include_directories(npide_intel PRIVATE "${CMAKE_BINARY_DIR}/generated")

# v1.4.0 (SR-21 / LSP-R9-02): embed resources/lsp/servers.json so the strict
# single-exe product carries the LSP manifest too (user entries still win).
include(cmake/GenerateLspManifest.cmake)
npide_generate_lsp_manifest("${NPIDE_RES}/lsp/servers.json" "${CMAKE_BINARY_DIR}/generated")
target_sources(npide_intel_obj PRIVATE "${CMAKE_BINARY_DIR}/generated/npide_generated_lsp_manifest.cpp")

# ----------------------------------------------------------- toolchain layer
npide_module(npide_toolchain "${NPIDE_SRC}/toolchain")
npide_mark_size_first_party(npide_toolchain_obj)
npide_mark_size_first_party(npide_toolchain)
target_link_libraries(npide_toolchain_obj
    PUBLIC npide_core npide_security npide_platform
    PRIVATE npide_json advapi32 ole32 shell32)
target_link_libraries(npide_toolchain
    PUBLIC npide_core npide_security npide_platform
    PRIVATE npide_json advapi32 ole32 shell32)

# --------------------------------------------------------------- ACP layer
# v1.4.0 (SR-22 / ACP-R9-01): Agent Client Protocol (NDJSON over stdio, zero
# network imports). Non-UI module; registered in cmake/BoundaryCheck.cmake.
npide_module(npide_acp "${NPIDE_SRC}/acp")
npide_mark_size_first_party(npide_acp_obj)
npide_mark_size_first_party(npide_acp)
target_link_libraries(npide_acp_obj
    PUBLIC npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain)
target_link_libraries(npide_acp
    PUBLIC npide_core npide_security npide_platform npide_editor npide_intel npide_toolchain)

# v1.4.1 (ACP-R10-01 / BR-85): embed the ACP agent template manifest so the
# standalone single-exe product discovers known CLI agents without external files.
include(cmake/GenerateAcpManifest.cmake)
npide_generate_acp_manifest("${NPIDE_RES}/acp/agents.json" "${CMAKE_BINARY_DIR}/generated")
target_sources(npide_acp_obj PRIVATE "${CMAKE_BINARY_DIR}/generated/npide_generated_acp_manifest.cpp")
target_include_directories(npide_acp_obj PRIVATE "${CMAKE_BINARY_DIR}/generated")
target_include_directories(npide_acp PRIVATE "${CMAKE_BINARY_DIR}/generated")

# ------------------------------------------------------------------- UI layer
npide_module(npide_ui "${NPIDE_SRC}/ui")
npide_mark_size_first_party(npide_ui_obj)
npide_mark_size_first_party(npide_ui)
target_link_libraries(npide_ui_obj
    PUBLIC npide_core npide_editor npide_intel npide_toolchain npide_security npide_platform npide_acp
    PRIVATE d2d1 dwrite dwmapi uxtheme comctl32 user32 gdi32 ole32 shcore imm32 shlwapi)
target_link_libraries(npide_ui
    PUBLIC npide_core npide_editor npide_intel npide_toolchain npide_security npide_platform npide_acp
    PRIVATE d2d1 dwrite dwmapi uxtheme comctl32 user32 gdi32 ole32 shcore imm32 shlwapi)

if(NPIDE_STANDALONE_EMBED_ONLY)
    target_compile_definitions(npide_ui_obj PRIVATE NPIDE_STANDALONE_EMBED_ONLY=1)
    target_compile_definitions(npide_ui INTERFACE NPIDE_STANDALONE_EMBED_ONLY=1)
    # v1.3.0 (HL-R8-03 / BR-62): the syntax-rule engine must also see the strict
    # single-exe macro at compile time (external syntax directories are ignored).
    target_compile_definitions(npide_intel_obj PRIVATE NPIDE_STANDALONE_EMBED_ONLY=1)
    message(STATUS "dual-product: STANDALONE (embedded-only themes)")
else()
    message(STATUS "dual-product: PORTABLE (external themes/ overrides enabled)")
endif()

# ------------------------------------------------------------ application exe
set(NPIDE_GENERATED_RES "${CMAKE_BINARY_DIR}/generated_res")
configure_file("${NPIDE_RES}/app.rc.in" "${NPIDE_GENERATED_RES}/app.rc" @ONLY)
add_custom_command(
    OUTPUT "${NPIDE_GENERATED_RES}/app.ico"
    COMMAND "${CMAKE_COMMAND}" -E copy "${NPIDE_RES}/app.ico" "${NPIDE_GENERATED_RES}/app.ico"
    DEPENDS "${NPIDE_RES}/app.ico" VERBATIM)
add_custom_target(npide_icon DEPENDS "${NPIDE_GENERATED_RES}/app.ico")

npide_glob_app_src(NPIDE_APP_SRC)
add_executable(NotePadLiteIDE WIN32 ${NPIDE_APP_SRC} "${NPIDE_GENERATED_RES}/app.rc")
npide_apply_defaults(NotePadLiteIDE)
npide_apply_security_flags(NotePadLiteIDE)
target_include_directories(NotePadLiteIDE PRIVATE "${CMAKE_BINARY_DIR}/generated_res")
target_link_libraries(NotePadLiteIDE PRIVATE npide_ui)
if(NPIDE_STANDALONE_EMBED_ONLY)
    target_compile_definitions(NotePadLiteIDE PRIVATE NPIDE_STANDALONE_EMBED_ONLY=1)
endif()
set_target_properties(NotePadLiteIDE PROPERTIES
    VS_DEBUGGER_WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}")
add_dependencies(NotePadLiteIDE npide_icon)

# ------------------------------------------------------------------- tests
if(NPIDE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

include(cmake/BoundaryCheck.cmake)

message(STATUS "")
message(STATUS "NotePad-LiteIDE ${PROJECT_VERSION}")
message(STATUS "  generator         : ${CMAKE_GENERATOR}")
message(STATUS "  tests             : ${NPIDE_BUILD_TESTS}")
message(STATUS "  ASan              : ${NPIDE_ENABLE_ASAN}")
message(STATUS "  LTO Release       : ${NPIDE_ENABLE_LTO}")
message(STATUS "  source dir        : ${PROJECT_SOURCE_DIR}")
message(STATUS "")
