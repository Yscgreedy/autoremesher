# Process-wide allocator selection for executable targets (autoremesher, arbench).
# Kept strictly PRIVATE on executables so AutoRemesher::core never overrides an
# external consumer's global allocator.

include_guard(GLOBAL)

set(AR_ALLOCATOR "mimalloc" CACHE STRING
    "Process allocator for executable targets (system, tbbmalloc, mimalloc)")
set_property(CACHE AR_ALLOCATOR PROPERTY STRINGS system tbbmalloc mimalloc)

string(TOLOWER "${AR_ALLOCATOR}" AR_ALLOCATOR_NORMALIZED)
if(NOT AR_ALLOCATOR_NORMALIZED MATCHES "^(system|tbbmalloc|mimalloc)$")
    message(FATAL_ERROR
        "Invalid AR_ALLOCATOR='${AR_ALLOCATOR}'. Expected one of: system, tbbmalloc, mimalloc.")
endif()

set(_ar_mimalloc_dir "${CMAKE_CURRENT_LIST_DIR}/../thirdparty/mimalloc")
if(AR_ALLOCATOR_NORMALIZED STREQUAL "mimalloc" AND NOT TARGET mimalloc-static)
    if(NOT EXISTS "${_ar_mimalloc_dir}/CMakeLists.txt")
        message(FATAL_ERROR
            "AR_ALLOCATOR=mimalloc requires thirdparty/mimalloc (${_ar_mimalloc_dir}).")
    endif()
    set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(MI_BUILD_OBJECT OFF CACHE BOOL "" FORCE)
    set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    if(APPLE)
        # Static mimalloc's macOS zone/interpose hooks conflict with dynamically
        # linked TBB/libc++ initialization; override C++ new/delete explicitly instead.
        set(MI_OVERRIDE OFF CACHE BOOL "" FORCE)
        set(MI_OSX_ZONE OFF CACHE BOOL "" FORCE)
        set(MI_OSX_INTERPOSE OFF CACHE BOOL "" FORCE)
    else()
        set(MI_OVERRIDE ON CACHE BOOL "" FORCE)
    endif()
    add_subdirectory("${_ar_mimalloc_dir}" "${CMAKE_BINARY_DIR}/_deps/mimalloc" EXCLUDE_FROM_ALL)
endif()

message(STATUS "AutoRemesher executable allocator: ${AR_ALLOCATOR_NORMALIZED}")

function(ar_apply_allocator target)
    if(AR_ALLOCATOR_NORMALIZED STREQUAL "mimalloc")
        target_link_libraries(${target} PRIVATE mimalloc-static)
        target_compile_definitions(${target} PRIVATE AR_USE_MIMALLOC=1)
        target_include_directories(${target} PRIVATE "${_ar_mimalloc_dir}/include")
    elseif(AR_ALLOCATOR_NORMALIZED STREQUAL "tbbmalloc")
        if(NOT TARGET TBB::tbbmalloc_proxy)
            message(FATAL_ERROR
                "AR_ALLOCATOR=tbbmalloc requires TBB::tbbmalloc_proxy. "
                "Rebuild oneTBB with -DTBBMALLOC_BUILD=ON -DTBBMALLOC_PROXY_BUILD=ON.")
        endif()
        target_link_libraries(${target} PRIVATE TBB::tbbmalloc_proxy)
        target_compile_definitions(${target} PRIVATE AR_USE_TBBMALLOC=1)
        if(MSVC AND WIN32)
            if(CMAKE_SIZEOF_VOID_P EQUAL 8)
                target_link_options(${target} PRIVATE /INCLUDE:__TBB_malloc_proxy)
            else()
                target_link_options(${target} PRIVATE /INCLUDE:___TBB_malloc_proxy)
            endif()
        endif()
        if(WIN32)
            foreach(_ar_tbbm IN ITEMS TBB::tbbmalloc TBB::tbbmalloc_proxy)
                if(TARGET ${_ar_tbbm})
                    add_custom_command(TARGET ${target} POST_BUILD
                        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                                "$<TARGET_FILE:${_ar_tbbm}>"
                                "$<TARGET_FILE_DIR:${target}>"
                        COMMENT "Copying ${_ar_tbbm} runtime DLL next to ${target}")
                endif()
            endforeach()
        endif()
    endif()
endfunction()
