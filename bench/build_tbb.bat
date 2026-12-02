@echo off
rem Builds the vendored oneTBB as a shared library into build\tbb\install.
rem Run from anywhere: the script locates the repository root itself.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0.."
if exist build\tbb\tbb_static.lib rmdir /s /q build\tbb
cmake -S thirdparty/tbb -B build/tbb -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DTBB_TEST=OFF -DTBBMALLOC_BUILD=OFF -DTBBMALLOC_PROXY_BUILD=OFF -DTBB_EXAMPLES=OFF -DTCM_BUILD=OFF -DTBB_STRICT=OFF
if errorlevel 1 exit /b 1
cmake --build build/tbb --parallel 16
if errorlevel 1 exit /b 1
cmake --install build/tbb --prefix build/tbb/install
