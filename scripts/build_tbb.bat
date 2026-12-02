@echo off
rem Build the vendored oneTBB into build\tbb as a shared library and install it
rem into build\tbb\install.
rem
rem No vcvars call is needed: CMake selects the installed Visual Studio generator
rem itself, which also keeps the script usable on a CI runner whose VS version
rem is not 18.
setlocal
cd /d "%~dp0.."

if exist build\tbb\tbb_static.lib rmdir /s /q build\tbb
if not exist build mkdir build

cmake -S thirdparty/tbb -B build\tbb ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DBUILD_SHARED_LIBS=ON ^
    -DTBB_TEST=OFF ^
    -DTBBMALLOC_BUILD=OFF ^
    -DTBBMALLOC_PROXY_BUILD=OFF ^
    -DTBB_EXAMPLES=OFF ^
    -DTCM_BUILD=OFF ^
    -DTBB_STRICT=OFF || exit /b 1

cmake --build build\tbb --config Release --parallel || exit /b 1
cmake --install build\tbb --config Release --prefix build\tbb\install || exit /b 1

if not exist build\tbb\install\bin\tbb12.dll (
    echo [build_tbb] failed: build\tbb\install\bin\tbb12.dll was not produced
    exit /b 1
)
if not exist build\tbb\install\lib\cmake\TBB\TBBConfig.cmake (
    echo [build_tbb] failed: build\tbb\install\lib\cmake\TBB\TBBConfig.cmake was not produced
    exit /b 1
)

echo [build_tbb] done: %CD%\build\tbb\install
endlocal
