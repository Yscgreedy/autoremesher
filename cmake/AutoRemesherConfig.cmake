# AutoRemesher package config - public headers (D2a) and static link (D2b).
#
# Imported targets:
#   AutoRemesher::headers   compile-only: both include roots + _USE_MATH_DEFINES
#   AutoRemesher::core      the eight module archives + third-party objects + TBB
#   AutoRemesher::base ...  per-module archives (for consumers that link a subset)
#
# Installed layout this file depends on:
#   <prefix>/include/AutoRemesher/...        public alias headers
#   <prefix>/src/core/...                    the real headers the aliases point at
#   <prefix>/include/vendor/...              meshoptimizer, isotropicremesher
#   <prefix>/include/oneapi/tbb/...          bundled oneTBB headers (if bundled)
#   <prefix>/lib/*.lib / *.a                 the static archives (and TBB import/shared libs)
#   <prefix>/bin/*.dll                       bundled TBB runtime DLL (Windows)
#   <prefix>/lib/cmake/AutoRemesher/         this file + AutoRemesherTargets.cmake
#
# The aliases include their target as "../../src/core/...", i.e. relative to
# <prefix>/include/AutoRemesher, which resolves inside the prefix exactly because
# the second root is <prefix>/src.  That is why both roots are exported and why the
# relative layout must not be flattened.
#
# Prefix recovery: this file lives three levels below the prefix
# (<prefix>/<libdir>/cmake/AutoRemesher).

get_filename_component(AutoRemesher_PREFIX "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

set(AutoRemesher_INCLUDE_DIRS
    "${AutoRemesher_PREFIX}/include"
    "${AutoRemesher_PREFIX}/src"
    "${AutoRemesher_PREFIX}/include/vendor"
    "${AutoRemesher_PREFIX}/include/vendor/isotropicremesher")

# Exported targets link against TBB::tbb.  Prefer a oneTBB CMake package bundled
# inside this prefix, and fall back to a system-installed oneTBB.
if(NOT TARGET TBB::tbb)
    if(EXISTS "${AutoRemesher_PREFIX}/lib/cmake/TBB/TBBConfig.cmake"
            OR EXISTS "${AutoRemesher_PREFIX}/lib64/cmake/TBB/TBBConfig.cmake")
        find_package(TBB CONFIG QUIET PATHS "${AutoRemesher_PREFIX}" NO_DEFAULT_PATH)
    endif()
    if(NOT TBB_FOUND)
        find_package(TBB CONFIG QUIET)
    endif()
    if(NOT TBB_FOUND)
        find_package(TBB QUIET)
    endif()
    if(NOT TBB_FOUND OR NOT TARGET TBB::tbb)
        message(FATAL_ERROR
            "AutoRemesher needs oneTBB at link time: no bundled TBBConfig.cmake under "
            "${AutoRemesher_PREFIX} and no system oneTBB package was found.")
    endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/AutoRemesherTargets.cmake")

if(NOT TARGET AutoRemesher::headers)
    add_library(AutoRemesher::headers INTERFACE IMPORTED)
    set_target_properties(AutoRemesher::headers PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${AutoRemesher_INCLUDE_DIRS}"
        # M_PI is used by the math helpers unless the consumer defines it itself;
        # the in-tree core libraries compile with the same define.
        INTERFACE_COMPILE_DEFINITIONS "_USE_MATH_DEFINES"
        INTERFACE_COMPILE_FEATURES "cxx_std_17")
endif()

set(AutoRemesher_LIBRARIES AutoRemesher::core)
set(AutoRemesher_FOUND TRUE)
