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
#   <prefix>/include/vendor/...              TBB, meshoptimizer, isotropicremesher
#   <prefix>/lib/*.lib                       the static archives and bundled TBB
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

# A static archive cannot inline its own dependencies, so the exported targets
# name the imported target `ar_tbb`.  Define it before loading the export:
# bundled archive first, a system oneAPI TBB second.
if(NOT TARGET ar_tbb)
    file(GLOB _ar_tbb_bundled
        "${AutoRemesher_PREFIX}/lib/*tbb*.lib"
        "${AutoRemesher_PREFIX}/lib64/*tbb*.lib"
        "${AutoRemesher_PREFIX}/lib/*tbb*.a"
        "${AutoRemesher_PREFIX}/lib64/*tbb*.a")
    list(LENGTH _ar_tbb_bundled _ar_tbb_count)
    if(_ar_tbb_count GREATER 0)
        list(GET _ar_tbb_bundled 0 _ar_tbb_location)
        add_library(ar_tbb STATIC IMPORTED)
        set_target_properties(ar_tbb PROPERTIES
            IMPORTED_LOCATION "${_ar_tbb_location}"
            INTERFACE_INCLUDE_DIRECTORIES "${AutoRemesher_PREFIX}/include/vendor")
    else()
        find_package(TBB QUIET)
        if(TBB_FOUND)
            add_library(ar_tbb INTERFACE IMPORTED)
            set_target_properties(ar_tbb PROPERTIES
                INTERFACE_LINK_LIBRARIES TBB::tbb)
        else()
            message(FATAL_ERROR
                "AutoRemesher needs TBB at link time: no bundled archive under "
                "${AutoRemesher_PREFIX}/lib and no system TBB package was found.")
        endif()
    endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/AutoRemesherTargets.cmake")

if(NOT TARGET AutoRemesher::headers)
    add_library(AutoRemesher::headers INTERFACE IMPORTED)
    set_target_properties(AutoRemesher::headers PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES "${AutoRemesher_INCLUDE_DIRS}"
        # M_PI is used by the math helpers unless the consumer defines it itself;
        # the in-tree core libraries compile with the same define.
        INTERFACE_COMPILE_DEFINITIONS "_USE_MATH_DEFINES")
endif()

set(AutoRemesher_LIBRARIES AutoRemesher::core)
set(AutoRemesher_FOUND TRUE)
