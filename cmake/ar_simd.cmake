# Controlled SIMD instruction set selection for AutoRemesher and arbench.
# Kept PRIVATE on internal static libraries and executables so external
# AutoRemesher::core consumers are never forced into host/AVX2 codegen.

include_guard(GLOBAL)
include(CheckCXXCompilerFlag)

set(AR_SIMD_ARCH "OFF" CACHE STRING
    "Target SIMD instruction set on x86_64 (OFF, AVX2, NATIVE)")
set_property(CACHE AR_SIMD_ARCH PROPERTY STRINGS OFF AVX2 NATIVE)

string(TOUPPER "${AR_SIMD_ARCH}" AR_SIMD_ARCH_NORMALIZED)
if(NOT AR_SIMD_ARCH_NORMALIZED MATCHES "^(OFF|AVX2|NATIVE)$")
    message(FATAL_ERROR
        "Invalid AR_SIMD_ARCH='${AR_SIMD_ARCH}'. Expected one of: OFF, AVX2, NATIVE.")
endif()

set(AR_SIMD_COMPILE_OPTIONS "")

if(NOT AR_SIMD_ARCH_NORMALIZED STREQUAL "OFF")
    set(_ar_simd_multi_arch FALSE)
    set(_ar_target_arch "${CMAKE_SYSTEM_PROCESSOR}")
    if(APPLE AND CMAKE_OSX_ARCHITECTURES)
        list(LENGTH CMAKE_OSX_ARCHITECTURES _ar_osx_arch_count)
        if(_ar_osx_arch_count GREATER 1)
            set(_ar_simd_multi_arch TRUE)
        else()
            set(_ar_target_arch "${CMAKE_OSX_ARCHITECTURES}")
        endif()
    endif()

    string(TOLOWER "${_ar_target_arch}" _ar_arch_lower)

    if(_ar_simd_multi_arch)
        message(STATUS
            "AutoRemesher SIMD: universal build (${CMAKE_OSX_ARCHITECTURES}); "
            "skipping AR_SIMD_ARCH=${AR_SIMD_ARCH_NORMALIZED}")
    elseif(_ar_arch_lower MATCHES "^(x86_64|amd64|x64)$")
        if(MSVC)
            if(AR_SIMD_ARCH_NORMALIZED STREQUAL "NATIVE")
                message(STATUS
                    "AutoRemesher SIMD: MSVC has no -march=native; mapping NATIVE to /arch:AVX2")
            endif()
            set(AR_SIMD_COMPILE_OPTIONS /arch:AVX2)
        elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
            if(AR_SIMD_ARCH_NORMALIZED STREQUAL "AVX2")
                set(AR_SIMD_COMPILE_OPTIONS -mavx2 -mfma)
            else()
                set(AR_SIMD_COMPILE_OPTIONS -march=native)
            endif()
        else()
            message(WARNING
                "AutoRemesher SIMD: unknown compiler '${CMAKE_CXX_COMPILER_ID}'; "
                "skipping AR_SIMD_ARCH=${AR_SIMD_ARCH_NORMALIZED}")
        endif()
    elseif(_ar_arch_lower MATCHES "^(arm64|aarch64)$")
        if(AR_SIMD_ARCH_NORMALIZED STREQUAL "NATIVE"
                AND NOT MSVC
                AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
            check_cxx_compiler_flag("-mcpu=native" AR_HAS_MCPU_NATIVE)
            if(AR_HAS_MCPU_NATIVE)
                set(AR_SIMD_COMPILE_OPTIONS -mcpu=native)
            else()
                check_cxx_compiler_flag("-march=native" AR_HAS_MARCH_NATIVE)
                if(AR_HAS_MARCH_NATIVE)
                    set(AR_SIMD_COMPILE_OPTIONS -march=native)
                endif()
            endif()
        else()
            message(STATUS
                "AutoRemesher SIMD: AR_SIMD_ARCH=${AR_SIMD_ARCH_NORMALIZED} "
                "uses default NEON on ARM64 (${_ar_target_arch})")
        endif()
    else()
        message(STATUS
            "AutoRemesher SIMD: AR_SIMD_ARCH=${AR_SIMD_ARCH_NORMALIZED} "
            "is not applicable on ${_ar_target_arch}")
    endif()
endif()

if(AR_SIMD_COMPILE_OPTIONS)
    message(STATUS "AutoRemesher SIMD (${AR_SIMD_ARCH_NORMALIZED}): ${AR_SIMD_COMPILE_OPTIONS}")
else()
    message(STATUS "AutoRemesher SIMD (${AR_SIMD_ARCH_NORMALIZED}): default baseline")
endif()

function(ar_apply_simd_options target)
    if(AR_SIMD_COMPILE_OPTIONS)
        target_compile_options(${target} PRIVATE ${AR_SIMD_COMPILE_OPTIONS})
    endif()
endfunction()
