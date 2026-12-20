# Reusable incremental static-recompilation module macro (Appendix J.2.2 + I.1.4 #4).
# Limits high-memory lld/ThinLTO link concurrency to avoid OOM across multi-module builds.
set_property(GLOBAL PROPERTY JOB_POOLS compile_pool=16 link_pool=2)
set(CMAKE_JOB_POOL_COMPILE compile_pool)
set(CMAKE_JOB_POOL_LINK link_pool)

include("${CMAKE_CURRENT_LIST_DIR}/AndroidStripArchive.cmake")

# Shared header-only PCH/flags base for all recompiled PE32+ modules (ARM64 Android target).
if(NOT TARGET recomp_pch_base)
    add_library(recomp_pch_base INTERFACE)
    target_include_directories(recomp_pch_base INTERFACE "${CMAKE_SOURCE_DIR}/runtime/include")
    target_compile_options(recomp_pch_base INTERFACE -O2 -std=c++20 -march=armv8-a+crc)
endif()

function(add_recompiled_pe_module)
    cmake_parse_arguments(ARG "" "MOD_NAME;PE_FILE;TRACE_MODE;METADATA_FILE;OPT_PROMOTE;STRIP_APK_SO;CHUNK_MAX_FUNCS" "" ${ARGN})
    if(NOT ARG_MOD_NAME OR NOT ARG_PE_FILE)
        message(FATAL_ERROR "add_recompiled_pe_module requires MOD_NAME and PE_FILE")
    endif()
    if(NOT ARG_TRACE_MODE)
        set(ARG_TRACE_MODE "off")
    endif()
    if(NOT ARG_OPT_PROMOTE)
        set(ARG_OPT_PROMOTE "on")
    endif()
    if(NOT DEFINED ARG_STRIP_APK_SO)
        set(ARG_STRIP_APK_SO "${RECOMP_STRIP_APK_SO}")
    endif()
    if(NOT ARG_CHUNK_MAX_FUNCS)
        set(ARG_CHUNK_MAX_FUNCS "200")
    endif()

    set(GEN_DIR "${CMAKE_BINARY_DIR}/gen_${ARG_MOD_NAME}")
    set(MANIFEST_FILE "${GEN_DIR}/chunk_manifest.cmake")

    set(LIFT_CMD
        "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/lifter_x64.py"
        --input "${ARG_PE_FILE}"
        --out-dir "${GEN_DIR}"
        --emit-trace-hooks "${ARG_TRACE_MODE}"
        --opt-promote "${ARG_OPT_PROMOTE}"
        --chunk-max-funcs "${ARG_CHUNK_MAX_FUNCS}"
        --emit-line-directives
        --emit-cmake-manifest "${MANIFEST_FILE}"
    )
    if(ARG_METADATA_FILE)
        list(APPEND LIFT_CMD --metadata "${ARG_METADATA_FILE}")
    endif()

    # 1. Invoke offline Lifter (write-if-changed protects Ninja mtime incremental builds)
    execute_process(
        COMMAND ${LIFT_CMD}
        RESULT_VARIABLE LIFT_RC
    )
    if(NOT LIFT_RC EQUAL 0)
        message(FATAL_ERROR "Lifter failed for ${ARG_MOD_NAME} (rc=${LIFT_RC})")
    endif()
    include("${MANIFEST_FILE}")

    # 2. Emit Android linker64-compatible librecomp_<mod>.so under Ninja link_pool
    set(TGT "recomp_${ARG_MOD_NAME}")
    add_library(${TGT} SHARED ${RECOMP_CHUNK_SRCS} "${GEN_DIR}/dispatch_table.cpp")
    set_target_properties(${TGT} PROPERTIES
        JOB_POOL_COMPILE compile_pool
        JOB_POOL_LINK link_pool
    )
    target_include_directories(${TGT} PRIVATE "${GEN_DIR}")
    target_link_libraries(${TGT} PRIVATE recomp_pch_base recomp_runtime_core)

    # 3. PCH + compact line-table DWARF for ARM64 -> x64 / Wine source crash symbolization
    if(EXISTS "${CMAKE_SOURCE_DIR}/runtime/include/recomp_helpers.hpp"
       AND EXISTS "${CMAKE_SOURCE_DIR}/runtime/include/recomp_neon_fixed.hpp")
        target_precompile_headers(${TGT} PRIVATE
            "${CMAKE_SOURCE_DIR}/runtime/include/recomp_helpers.hpp"
            "${CMAKE_SOURCE_DIR}/runtime/include/recomp_neon_fixed.hpp"
        )
    endif()
    target_compile_options(${TGT} PRIVATE -fvisibility=hidden -gline-tables-only)

    # 4. Archive unstripped .so for offline symbolize_crash.py and optionally strip APK output
    recomp_archive_and_strip_so(${TGT} STRIP_IN_PLACE "${ARG_STRIP_APK_SO}")
endfunction()
