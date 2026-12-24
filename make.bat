@echo off
REM Build scadup on Windows. Needs CMake and a generator (Visual Studio by default).
setlocal

if "%1"=="clean" (
    if exist build rmdir /s /q build
    if exist target\lib rmdir /s /q target\lib
    if exist target\include rmdir /s /q target\include
    echo cleaned
    exit /b 0
)

if not exist build mkdir build

cmake -S . -B build
if errorlevel 1 exit /b 1

cmake --build build --config Release
if errorlevel 1 exit /b 1

echo Build output: build\test\Release\scadup.exe

REM Smoke test: one publish() must reach one live subscriber
powershell -ExecutionPolicy Bypass -File ci\smoke-test.ps1
if errorlevel 1 exit /b 1

REM Functional tests: C++ API integration (Pub/Sub, unicast, E2E transfer, restart)
pushd build
ctest -C Release --output-on-failure -R functional
set TEST_RC=%errorlevel%
popd
if not "%TEST_RC%"=="0" exit /b %TEST_RC%

echo Smoke and functional tests passed.
endlocal
