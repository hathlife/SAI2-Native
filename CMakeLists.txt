cmake_minimum_required(VERSION 3.22)
project(SAI2Native LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Dual-mode build switches (CLI verification carrier vs Android APK packaging)
option(RECOMP_BUILD_CLI "Build headless ARM64/host CLI runner & P0 probes" ON)
option(RECOMP_BUILD_TESTS "Build native runtime unit/EH test harnesses" ON)
option(RECOMP_ENABLE_TRACE "Enable FNV-1a BB/INSN trace hooks in runtime" OFF)
option(RECOMP_FAST_PMULHRSW "Allow single-instruction SQRDMULH for Q15 pmulhrsw (non-negative pixel domain)" OFF)
option(RECOMP_STRIP_APK_SO "Strip debug sections from .so after archiving unstripped symbols" OFF)
set(TARGET_APP "sai2" CACHE STRING "Declarative target app directory under apps/<TARGET_APP>")

set(TARGET_APP_DIR "${CMAKE_SOURCE_DIR}/apps/${TARGET_APP}")
set(TARGET_APP_MANIFEST "${TARGET_APP_DIR}/manifest.json")
if(NOT EXISTS "${TARGET_APP_MANIFEST}")
    message(FATAL_ERROR "Target app manifest not found: ${TARGET_APP_MANIFEST}")
endif()
message(STATUS "[SAI2-Native] Target app: ${TARGET_APP} (${TARGET_APP_MANIFEST})")

include("${CMAKE_SOURCE_DIR}/cmake/RecompModule.cmake")

find_package(Python3 COMPONENTS Interpreter QUIET)

# ============================================================================
# Core runtime library (librecomp_runtime_core.so / static for CLI)
# ============================================================================
set(RECOMP_RUNTIME_CORE_SRCS
    runtime/src/core/module_manager.cpp
    runtime/src/core/abi_thunks.cpp
    runtime/src/core/pe_runner.cpp
    runtime/src/core/lpk_patcher.cpp
    runtime/src/mem/guest_heap.cpp
    runtime/src/os/guest_thread.cpp
    runtime/src/os/guest_seh.cpp
    runtime/src/os/ntdll_kernel_hle.cpp
    runtime/src/os/private_profile_ini.cpp
    runtime/src/os/ucrt_printf.cpp
    runtime/src/gui/user32_wm.cpp
    runtime/src/gui/gdi_skia.cpp
    runtime/src/gui/font_harfbuzz.cpp
    runtime/src/input/agdk_stylus_bridge.cpp
    runtime/src/input/ime_bridge.cpp
    runtime/src/dialog/com_file_dialog.cpp
    runtime/src/dialog/saf_lease_table.cpp
    runtime/src/gfx/d3d11_dxvk_proxy.cpp
    runtime/src/gfx/wgl_angle_proxy.cpp
)

if(EXISTS "${TARGET_APP_DIR}/overrides.cpp")
    list(APPEND RECOMP_RUNTIME_CORE_SRCS "${TARGET_APP_DIR}/overrides.cpp")
endif()

if(ANDROID)
    add_library(recomp_runtime_core SHARED ${RECOMP_RUNTIME_CORE_SRCS})
else()
    add_library(recomp_runtime_core STATIC ${RECOMP_RUNTIME_CORE_SRCS})
endif()

target_include_directories(recomp_runtime_core
    PUBLIC
        "${CMAKE_SOURCE_DIR}/runtime/include"
)

target_compile_definitions(recomp_runtime_core
    PUBLIC
        RECOMP_TARGET_APP="${TARGET_APP}"
        $<$<BOOL:${RECOMP_ENABLE_TRACE}>:RECOMP_ENABLE_TRACE=1>
        $<$<BOOL:${RECOMP_FAST_PMULHRSW}>:RECOMP_FAST_PMULHRSW=1>
)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(recomp_runtime_core PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -gline-tables-only
    )
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
        target_compile_options(recomp_runtime_core PUBLIC -march=armv8-a+crc)
    endif()
endif()

if(ANDROID)
    target_link_libraries(recomp_runtime_core PUBLIC android log dl)
    recomp_archive_and_strip_so(recomp_runtime_core STRIP_IN_PLACE "${RECOMP_STRIP_APK_SO}")
elseif(UNIX)
    target_link_libraries(recomp_runtime_core PUBLIC pthread dl)
endif()

# Optional third_party hooks (enabled automatically once submodules/prebuilts are populated)
if(EXISTS "${CMAKE_SOURCE_DIR}/third_party/mimalloc/CMakeLists.txt")
    set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/mimalloc)
    target_link_libraries(recomp_runtime_core PRIVATE mimalloc-static)
    target_compile_definitions(recomp_runtime_core PRIVATE RECOMP_USE_MIMALLOC=1)
endif()

# ============================================================================
# CLI mode targets (P0 probes + headless CLI runner)
# ============================================================================
if(RECOMP_BUILD_CLI)
    add_executable(recomp_cli runtime/src/core/main_cli.cpp)
    target_link_libraries(recomp_cli PRIVATE recomp_runtime_core)

    if(ANDROID OR UNIX)
        add_executable(p0_constraints_probe runtime/src/p0_constraints_probe.cpp)
        target_include_directories(p0_constraints_probe PRIVATE "${CMAKE_SOURCE_DIR}/runtime/include")
        if(NOT ANDROID)
            target_link_libraries(p0_constraints_probe PRIVATE pthread)
        endif()
    endif()
endif()

if(RECOMP_BUILD_TESTS)
    add_executable(eh_tests tests/eh_tests.cpp)
    target_link_libraries(eh_tests PRIVATE recomp_runtime_core)

    add_executable(gui_p2a_tests tests/gui_p2a_tests.cpp)
    target_link_libraries(gui_p2a_tests PRIVATE recomp_runtime_core)

    add_executable(p2b_wintab_tests tests/p2b_wintab_tests.cpp)
    target_link_libraries(p2b_wintab_tests PRIVATE recomp_runtime_core)

    add_executable(p3_multimod_saf_tests tests/p3_multimod_saf_tests.cpp)
    target_link_libraries(p3_multimod_saf_tests PRIVATE recomp_runtime_core)
endif()
