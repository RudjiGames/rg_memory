@echo off
setlocal
cd /d "%~dp0..\..\..\.."
set "RGM_VCVARS=C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%RGM_VCVARS%" set "RGM_VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%RGM_VCVARS%" exit /b 2
call "%RGM_VCVARS%" >nul 2>&1
if not "%errorlevel%"=="0" exit /b 2
set "RGM_OUT=%TEMP%\omni-checks\rg_memory_hash_batch"
set "RGM_FLAGS=/O2 /MD"
if /i "%~1"=="asan" (
 set "RGM_OUT=%RGM_OUT%_asan"
 set "RGM_FLAGS=/Od /Zi /MD /fsanitize=address"
)
set "RGM_CC=cl"
if /i "%~2"=="clang" (
 set "RGM_CC=clang-cl"
 set "RGM_OUT=%RGM_OUT%_clang"
)
if not exist "%RGM_OUT%" mkdir "%RGM_OUT%"
%RGM_CC% /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs /c ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\library.pdb" ^
 src/libs/rg_memory/src/rg_arena.c src/libs/rg_memory/src/rg_hash_map.c ^
 src/libs/rg_memory/src/rg_hash_trie.c src/libs/rg_memory/src/rg_hash_index.c
if not "%errorlevel%"=="0" exit /b 1
%RGM_CC% /nologo /std:c++17 /EHsc /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\checks.pdb" /Fe:"%RGM_OUT%\hash_batch_checks.exe" ^
 src/libs/rg_memory/tests/hash_batch_checks.cpp "%RGM_OUT%\rg_arena.obj" ^
 "%RGM_OUT%\rg_hash_map.obj" "%RGM_OUT%\rg_hash_trie.obj" "%RGM_OUT%\rg_hash_index.obj"
if not "%errorlevel%"=="0" exit /b 1
"%RGM_OUT%\hash_batch_checks.exe"
if not "%errorlevel%"=="0" exit /b 1
if /i not "%~1"=="perf" exit /b 0
"%RGM_OUT%\hash_batch_checks.exe" --bench
exit /b %errorlevel%
