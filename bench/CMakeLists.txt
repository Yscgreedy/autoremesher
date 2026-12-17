cmake_minimum_required(VERSION 3.20)
project(arbench C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(AR_ENABLE_CCACHE "Use sccache/ccache compiler launcher when available" ON)
option(AR_ENABLE_LTCG "Enable whole-program optimization (LTCG/LTO) in Release builds" ON)
if(AR_ENABLE_CCACHE AND (NOT CMAKE_CXX_COMPILER_LAUNCHER OR NOT CMAKE_C_COMPILER_LAUNCHER))
    find_program(AR_CCACHE_PROGRAM NAMES sccache ccache)
    if(AR_CCACHE_PROGRAM)
        if(NOT CMAKE_C_COMPILER_LAUNCHER)
            set(CMAKE_C_COMPILER_LAUNCHER "${AR_CCACHE_PROGRAM}")
        endif()
        if(NOT CMAKE_CXX_COMPILER_LAUNCHER)
            set(CMAKE_CXX_COMPILER_LAUNCHER "${AR_CCACHE_PROGRAM}")
        endif()
        message(STATUS "arbench compiler launcher: ${AR_CCACHE_PROGRAM}")
    endif()
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ar_simd.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ar_allocator.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/ar_pgo.cmake")

# oneTBB (vendored shared install produced by scripts/build_tbb.bat, or system oneTBB)
set(AR_TBB_INSTALL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/tbb/install" CACHE PATH
    "Installed oneTBB prefix produced by scripts/build_tbb.bat")
if(AR_TBB_INSTALL_DIR AND EXISTS "${AR_TBB_INSTALL_DIR}")
    find_package(TBB CONFIG QUIET PATHS "${AR_TBB_INSTALL_DIR}" NO_DEFAULT_PATH)
endif()
if(NOT TBB_FOUND)
    find_package(TBB CONFIG QUIET)
endif()
if(NOT TBB_FOUND)
    find_package(TBB QUIET)
endif()
if(NOT TBB_FOUND OR NOT TARGET TBB::tbb)
    message(FATAL_ERROR
        "oneTBB not found for arbench. Run scripts\\build_tbb.bat or pass -DTBB_DIR=...")
endif()

# Same generated manifest as the main build (cmake/core_sources.cmake).
include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/core_sources.cmake")
set(CORE_SRC "")
foreach(_ar_src IN LISTS AUTOREMESHER_CORE_MODULE_SOURCES)
    list(APPEND CORE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../${_ar_src}")
endforeach()
file(GLOB ISOTROPIC_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/isotropicremesher/*.cpp")
file(GLOB MESHOPT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/meshoptimizer/src/*.cpp")

add_executable(arbench
    main.cpp
    ${CORE_SRC}
    ${ISOTROPIC_SRC}
    ${MESHOPT_SRC}
)

target_include_directories(arbench PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/eigen"
    "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/meshoptimizer/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/isotropicremesher"
)

target_compile_definitions(arbench PRIVATE NOMINMAX __TBB_NO_IMPLICIT_LINKAGE=1)

if(MSVC)
    set(_ar_msvc_fp /fp:fast)
    if(AR_SIMD_COMPILE_OPTIONS OR AR_STRICT_FP)
        set(_ar_msvc_fp /fp:precise)
    else()
        set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/../src/core/numeric/mixedintegerleastsquares.cpp"
            APPEND PROPERTY COMPILE_OPTIONS /fp:precise)
    endif()
    if(NOT AR_PGO_MODE STREQUAL "OFF")
        target_compile_options(arbench PRIVATE /O2 ${_ar_msvc_fp} /bigobj /utf-8 /W1 /Zi /GL)
        target_link_options(arbench PRIVATE /DEBUG)
    elseif(AR_ENABLE_LTCG)
        target_compile_options(arbench PRIVATE /O2 ${_ar_msvc_fp} /bigobj /utf-8 /W1 /Zi /GL)
        target_link_options(arbench PRIVATE /LTCG /DEBUG)
        set_property(TARGET arbench PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    else()
        target_compile_options(arbench PRIVATE /O2 ${_ar_msvc_fp} /bigobj /utf-8 /W1 /Zi)
        target_link_options(arbench PRIVATE /DEBUG)
    endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    set(_ar_fp_contract -ffp-contract=fast)
    if(AR_STRICT_FP)
        set(_ar_fp_contract -ffp-contract=off)
        # The contract is not a Release-only property (the MSVC branch above
        # already applies it to every configuration).
        target_compile_options(arbench PRIVATE $<$<NOT:$<CONFIG:Release>>:${_ar_fp_contract}>)
    endif()
    target_compile_options(arbench PRIVATE
        $<$<CONFIG:Release>:-fno-math-errno ${_ar_fp_contract}>)
endif()
ar_pgo_apply(arbench)
ar_apply_simd_options(arbench)
ar_apply_allocator(arbench)

target_link_libraries(arbench PRIVATE TBB::tbb)
if(WIN32)
    target_link_libraries(arbench PRIVATE psapi dbghelp)
    add_custom_command(TARGET arbench POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:TBB::tbb>"
                "$<TARGET_FILE_DIR:arbench>"
        COMMENT "Copying TBB runtime DLL next to arbench")
elseif(APPLE)
    set_target_properties(arbench PROPERTIES BUILD_RPATH "@loader_path")
elseif(UNIX)
    set_target_properties(arbench PROPERTIES BUILD_RPATH "$ORIGIN")
endif()
