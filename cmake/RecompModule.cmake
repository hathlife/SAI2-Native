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
    set(STAMP_FILE "${GEN_DIR}/.lift_args.stamp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/tools/lifter_x64.py"
        "${CMAKE_SOURCE_DIR}/tools/reg_promote_pass.py"
        "${ARG_PE_FILE}"
    )
    set(_WANT_STAMP "${ARG_PE_FILE}|${ARG_METADATA_FILE}|${ARG_TRACE_MODE}|${ARG_OPT_PROMOTE}|${ARG_CHUNK_MAX_FUNCS}")
    set(_NEED_LIFT ON)
    if(EXISTS "${MANIFEST_FILE}" AND EXISTS "${STAMP_FILE}")
        file(READ "${STAMP_FILE}" _CUR_STAMP)
        string(STRIP "${_CUR_STAMP}" _CUR_STAMP)
        if(_CUR_STAMP STREQUAL "${_WANT_STAMP}"
           AND NOT "${ARG_PE_FILE}" IS_NEWER_THAN "${STAMP_FILE}"
           AND NOT "${CMAKE_SOURCE_DIR}/tools/lifter_x64.py" IS_NEWER_THAN "${STAMP_FILE}"
           AND NOT "${CMAKE_SOURCE_DIR}/tools/reg_promote_pass.py" IS_NEWER_THAN "${STAMP_FILE}")
            if(NOT ARG_METADATA_FILE OR NOT "${ARG_METADATA_FILE}" IS_NEWER_THAN "${STAMP_FILE}")
                set(_NEED_LIFT OFF)
            endif()
        endif()
    endif()

    # 1. Invoke offline Lifter (write-if-changed protects Ninja mtime incremental builds)
    if(_NEED_LIFT)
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
        execute_process(
            COMMAND ${LIFT_CMD}
            RESULT_VARIABLE LIFT_RC
        )
        if(NOT LIFT_RC EQUAL 0)
            message(FATAL_ERROR "Lifter failed for ${ARG_MOD_NAME} (rc=${LIFT_RC})")
        endif()
        file(WRITE "${STAMP_FILE}" "${_WANT_STAMP}\n")
    else()
        message(STATUS "[RecompModule] ${ARG_MOD_NAME}: reusing up-to-date lifted chunks in ${GEN_DIR}")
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
