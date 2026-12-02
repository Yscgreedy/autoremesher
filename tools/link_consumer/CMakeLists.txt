cmake_minimum_required(VERSION 3.20)
project(ARLinkConsumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Exactly what an out-of-tree user does: one find_package, one target.
#   cmake -S . -B build -DCMAKE_PREFIX_PATH=<install prefix>
find_package(AutoRemesher REQUIRED CONFIG)
message(STATUS "AutoRemesher_PREFIX = ${AutoRemesher_PREFIX}")
message(STATUS "AutoRemesher_LIBRARIES = ${AutoRemesher_LIBRARIES}")

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE AutoRemesher::core)
if(WIN32 AND TARGET TBB::tbb)
    add_custom_command(TARGET consumer POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:TBB::tbb>"
                "$<TARGET_FILE_DIR:consumer>"
        COMMENT "Copying TBB runtime DLL next to consumer")
endif()
