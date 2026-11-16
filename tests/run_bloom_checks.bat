@echo off
setlocal
cd /d "%~dp0..\..\..\.."
set "RGM_VCVARS=C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%RGM_VCVARS%" set "RGM_VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%RGM_VCVARS%" exit /b 2
call "%RGM_VCVARS%" >nul 2>&1
set "RGM_OUT=%TEMP%\omni-checks\rg_memory_bloom"
set "RGM_FLAGS=/O2 /MD"
if /i "%~1"=="asan" (
 set "RGM_OUT=%TEMP%\omni-checks\rg_memory_bloom_asan"
 set "RGM_FLAGS=/Od /Zi /MD /fsanitize=address"
)
if not exist "%RGM_OUT%" mkdir "%RGM_OUT%"
cl /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\bloom_checks.pdb" /Fe:"%RGM_OUT%\bloom_checks.exe" ^
 src/libs/rg_memory/tests/bloom_checks.c src/libs/rg_memory/src/rg_arena.c src/libs/rg_memory/src/rg_bloom_filter.c
if errorlevel 1 exit /b 1
if /i "%~1"=="bench" (
 "%RGM_OUT%\bloom_checks.exe" bench
) else (
 "%RGM_OUT%\bloom_checks.exe"
)
exit /b %errorlevel%
