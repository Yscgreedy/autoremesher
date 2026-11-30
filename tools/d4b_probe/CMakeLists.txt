cmake_minimum_required(VERSION 3.20)
project(ARD4bProbe LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The exact include set a module target receives (no `src` root), taken from
# build/cli/ar_core_geom.vcxproj.
function(probe_target name source)
    add_executable(${name} ${source})
    target_include_directories(${name} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/eigen"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/meshoptimizer/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/isotropicremesher"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../thirdparty/tbb/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../../build/cli/views/geom")
    target_compile_definitions(${name} PRIVATE _USE_MATH_DEFINES NOMINMAX)
endfunction()

probe_target(downward downward.cpp)
probe_target(upward upward.cpp)
