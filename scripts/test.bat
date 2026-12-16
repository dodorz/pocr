@echo off
rem ============================================================
rem  pocr reading-order unit test (no OCR models, no deps)
rem ============================================================
setlocal
set "ROOT=%~dp0.."

rem ---- locate MSVC via vswhere (works for any VS version) ----
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "VSWHERE=%ProgramFiles%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSINSTALL="
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%i"
)
set "VCVARS=%VSINSTALL%\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" echo [ERROR] MSVC x64 Build Tools not found. Install VS Build Tools with the C++ workload.
if not exist "%VCVARS%" exit /b 1

call "%VCVARS%"
if errorlevel 1 goto :fail

if not exist "%ROOT%\build\tests" mkdir "%ROOT%\build\tests"
pushd "%ROOT%\build\tests"
cl /nologo /std:c++17 /EHsc /W4 /I "%ROOT%\src" ^
    "%ROOT%\tests\reading_order_test.cpp" "%ROOT%\src\reading_order.cpp" ^
    /Fe:reading_order_test.exe
if errorlevel 1 (
    popd
    goto :fail
)
reading_order_test.exe
set "RC=%ERRORLEVEL%"
popd
exit /b %RC%

:fail
echo.
echo TEST FAILED
exit /b 1
