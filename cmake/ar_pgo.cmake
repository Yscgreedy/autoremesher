# Optional profile-guided optimization (PGO) support.
#
# Modes:
#   OFF       (default) -- no PGO flags; the Release build is byte-for-byte the
#              build this repository produced before this file existed.
#   GENERATE  -- instrument every target for profile collection.
#   USE       -- consume the profile collected from the GENERATE build.
#
# MSVC: /GL objects linked with /LTCG:PGI produce an instrumented executable
# and a per-target .pgd; after training, /LTCG:PGO relinks the same /GL objects.
# GCC:  -fprofile-generate=<dir> -> -fprofile-use=<dir> (gcda files in dir).
# Clang/AppleClang: -fprofile-generate=<dir> -> merged.profdata produced by
# llvm-profdata merge -> -fprofile-use=<merged.profdata>.
#
# The profile database lives outside the source tree (AR_PGO_PROFILE_DIR,
# default <build>/pgo-profile) so switching GENERATE/USE in one build directory
# never dirties git and never requires cleaning the whole build.

set(AR_PGO_MODE "OFF" CACHE STRING "PGO mode: OFF, GENERATE or USE")
set_property(CACHE AR_PGO_MODE PROPERTY STRINGS OFF GENERATE USE)
set(AR_PGO_PROFILE_DIR "${CMAKE_BINARY_DIR}/pgo-profile" CACHE PATH
    "Directory holding PGO profiles (MSVC .pgd, GCC .gcda, Clang .profraw/.profdata)")
string(TOUPPER "${AR_PGO_MODE}" _ar_pgo_mode)
if(NOT _ar_pgo_mode MATCHES "^(OFF|GENERATE|USE)$")
    message(FATAL_ERROR "AR_PGO_MODE must be OFF, GENERATE or USE (got '${AR_PGO_MODE}')")
endif()
set(AR_PGO_MODE "${_ar_pgo_mode}" CACHE STRING "PGO mode: OFF, GENERATE or USE" FORCE)

if(NOT AR_PGO_MODE STREQUAL "OFF")
    file(MAKE_DIRECTORY "${AR_PGO_PROFILE_DIR}")
endif()

# Per-target MSVC profile database.  Each executable accumulates its own .pgd;
# two executables sharing one .pgd would embed the other image's profile header.
function(ar_pgo_msvc_profile target out_var)
    set(${out_var} "${AR_PGO_PROFILE_DIR}/${target}.pgd" PARENT_SCOPE)
endfunction()

# Compile-side PGO flags for one target in Release.  MSVC callers already add
# /GL; Unix callers keep their existing LTO flags and get the profile flags here.
function(ar_pgo_apply target)
    if(AR_PGO_MODE STREQUAL "OFF")
        return()
    endif()
    get_target_property(_ar_pgo_type ${target} TYPE)
    if(MSVC)
        ar_pgo_msvc_profile(${target} _ar_pgo_pgd)
        if(AR_PGO_MODE STREQUAL "GENERATE")
            set(_ar_pgo_link "/LTCG:PGInstrument" "/PGD:${_ar_pgo_pgd}")
        else()
            set(_ar_pgo_link "/LTCG:PGOptimize" "/PGD:${_ar_pgo_pgd}")
        endif()
        if(_ar_pgo_type STREQUAL "EXECUTABLE")
            if(AR_PGO_MODE STREQUAL "USE" AND NOT EXISTS "${_ar_pgo_pgd}")
                message(FATAL_ERROR
                    "PGO profile missing: ${_ar_pgo_pgd}. Build with AR_PGO_MODE=GENERATE, "
                    "train with scripts/pgo_train.py, then configure AR_PGO_MODE=USE.")
            endif()
            foreach(_ar_pgo_opt IN LISTS _ar_pgo_link)
                target_link_options(${target} PRIVATE
                    "$<$<CONFIG:Release>:${_ar_pgo_opt}>")
            endforeach()
        endif()
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
        if(AR_PGO_MODE STREQUAL "GENERATE")
            target_compile_options(${target} PRIVATE
                "$<$<CONFIG:Release>:-fprofile-generate=${AR_PGO_PROFILE_DIR}>")
            if(_ar_pgo_type STREQUAL "EXECUTABLE")
                target_link_options(${target} PRIVATE
                    "$<$<CONFIG:Release>:-fprofile-generate=${AR_PGO_PROFILE_DIR}>")
            endif()
        else()
            set(_ar_pgo_data "${AR_PGO_PROFILE_DIR}/merged.profdata")
            if(NOT EXISTS "${_ar_pgo_data}")
                message(FATAL_ERROR
                    "PGO profile missing: ${_ar_pgo_data}. Build with AR_PGO_MODE=GENERATE, "
                    "train (merging .profraw via llvm-profdata), then configure AR_PGO_MODE=USE.")
            endif()
            target_compile_options(${target} PRIVATE
                "$<$<CONFIG:Release>:-fprofile-use=${_ar_pgo_data}>")
        endif()
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        if(AR_PGO_MODE STREQUAL "GENERATE")
            target_compile_options(${target} PRIVATE
                "$<$<CONFIG:Release>:-fprofile-generate=${AR_PGO_PROFILE_DIR}>")
            if(_ar_pgo_type STREQUAL "EXECUTABLE")
                target_link_options(${target} PRIVATE
                    "$<$<CONFIG:Release>:-fprofile-generate=${AR_PGO_PROFILE_DIR}>")
            endif()
        else()
            target_compile_options(${target} PRIVATE
                "$<$<CONFIG:Release>:-fprofile-use=${AR_PGO_PROFILE_DIR}>"
                "$<$<CONFIG:Release>:-fprofile-correction>")
        endif()
    else()
        message(FATAL_ERROR
            "AR_PGO_MODE=${AR_PGO_MODE} is not implemented for compiler ${CMAKE_CXX_COMPILER_ID}")
    endif()
endfunction()
