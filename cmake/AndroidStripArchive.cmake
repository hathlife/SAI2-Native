# Archives unstripped shared libraries for offline crash symbolization (tools/symbolize_crash.py)
# and optionally strips debug sections from APK-packaged .so artifacts via NDK llvm-strip.

function(recomp_archive_and_strip_so TARGET_NAME)
    cmake_parse_arguments(ARG "" "STRIP_IN_PLACE" "" ${ARGN})
    if(NOT DEFINED ARG_STRIP_IN_PLACE)
        set(ARG_STRIP_IN_PLACE OFF)
    endif()

    set(_abi "${ANDROID_ABI}")
    if(NOT _abi)
        set(_abi "arm64-v8a")
    endif()
    set(_unstripped_dir "${CMAKE_BINARY_DIR}/symbols/${_abi}")

    # 1. Always archive the full unstripped .so (with -gline-tables-only DWARF) before any strip.
    add_custom_command(TARGET "${TARGET_NAME}" POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_unstripped_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:${TARGET_NAME}>" "${_unstripped_dir}/$<TARGET_FILE_NAME:${TARGET_NAME}>"
        COMMENT "Archiving unstripped symbols for ${TARGET_NAME} -> ${_unstripped_dir}"
    )

    # 2. Strip debug info from the APK-facing artifact when requested and llvm-strip is available.
    if(ARG_STRIP_IN_PLACE)
        get_filename_component(_cxx_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
        find_program(RECOMP_LLVM_STRIP
            NAMES llvm-strip llvm-strip.exe
            HINTS "${CMAKE_ANDROID_NDK_TOOLCHAIN_ROOT}/bin" "${_cxx_dir}"
        )
        if(RECOMP_LLVM_STRIP)
            add_custom_command(TARGET "${TARGET_NAME}" POST_BUILD
                COMMAND "${RECOMP_LLVM_STRIP}" --strip-debug "$<TARGET_FILE:${TARGET_NAME}>"
                COMMENT "Stripping debug sections from ${TARGET_NAME} (archived copy kept intact)"
            )
        else()
            message(STATUS "[AndroidStripArchive] llvm-strip not found; skipping in-place strip for ${TARGET_NAME}")
        endif()
    endif()
endfunction()
