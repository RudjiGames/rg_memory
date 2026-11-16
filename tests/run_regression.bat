@echo off
setlocal
cd /d "%~dp0..\..\..\.."
set "RGM_ROOT=%CD%"
set "RGM_ARCH=x64"
set "RGM_FLAGS=/O2 /MD"
for %%a in (%*) do if /i "%%~a"=="x86" set "RGM_ARCH=x86"
for %%a in (%*) do if /i "%%~a"=="asan" set "RGM_FLAGS=/Od /Zi /MD /fsanitize=address"
set "RGM_VCVARS=C:\Program Files\Microsoft Visual Studio\18\Insiders\VC\Auxiliary\Build\vcvarsall.bat"
if not exist "%RGM_VCVARS%" set "RGM_VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
if not exist "%RGM_VCVARS%" exit /b 2
call "%RGM_VCVARS%" %RGM_ARCH% >nul 2>&1
set "RGM_OUT=%TEMP%\omni-checks\rg_memory_checks_%RGM_ARCH%"
if not exist "%RGM_OUT%" mkdir "%RGM_OUT%"
cl /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\regression.pdb" /Fe:"%RGM_OUT%\regression.exe" ^
 src/libs/rg_memory/tests/rg_memory_regression.c src/libs/rg_memory/src/rg_arena.c src/libs/rg_memory/src/rg_hash_map.c
if errorlevel 1 exit /b 1
cl /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\bloom_concurrency.pdb" /Fe:"%RGM_OUT%\bloom_concurrency.exe" ^
 src/libs/rg_memory/tests/bloom_concurrency_regression.c src/libs/rg_memory/src/rg_arena.c src/libs/rg_memory/src/rg_bloom_filter.c
if errorlevel 1 exit /b 1
cl /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\growable_arena.pdb" /Fe:"%RGM_OUT%\growable_arena.exe" ^
 src/libs/rg_memory/tests/growable_arena_checks.c src/libs/rg_memory/src/rg_arena.c src/libs/rg_memory/src/rg_hash_map.c
if errorlevel 1 exit /b 1
cl /nologo /c /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /DrgArenaAllocAligned=rgTestArenaAllocAligned /DrgArenaRestore=rgTestArenaRestore ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\growable_hash.pdb" ^
 src/libs/rg_memory/src/rg_hash_trie.c src/libs/rg_memory/src/rg_hash_index.c
if errorlevel 1 exit /b 1
cl /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\growable_hash.pdb" /Fe:"%RGM_OUT%\growable_hash.exe" ^
 src/libs/rg_memory/tests/growable_hash_rollback_checks.c src/libs/rg_memory/src/rg_arena.c ^
 "%RGM_OUT%\rg_hash_trie.obj" "%RGM_OUT%\rg_hash_index.obj"
if errorlevel 1 exit /b 1
cl /nologo /std:c11 /W4 /WX %RGM_FLAGS% /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\arena_checks.pdb" /Fe:"%RGM_OUT%\arena_checks.exe" ^
 src/libs/rg_memory/tests/arena_checks.c src/libs/rg_memory/src/rg_arena.c
if errorlevel 1 exit /b 1
pushd "%RGM_OUT%"
set "RGM_FAILED=0"
for %%m in (alignment retain lifecycle topdown fileoverflow mapownership mapfile) do "%RGM_OUT%\regression.exe" %%m || set "RGM_FAILED=1"
"%RGM_OUT%\bloom_concurrency.exe" || set "RGM_FAILED=1"
"%RGM_OUT%\growable_arena.exe" || set "RGM_FAILED=1"
"%RGM_OUT%\growable_hash.exe" || set "RGM_FAILED=1"
"%RGM_OUT%\arena_checks.exe" || set "RGM_FAILED=1"
"%RGM_OUT%\arena_checks.exe" commitlimit || set "RGM_FAILED=1"
popd
if "%RGM_FAILED%"=="1" exit /b 1
set "RGM_PERF=0"
for %%a in (%*) do if /i "%%~a"=="perf" set "RGM_PERF=1"
if "%RGM_PERF%"=="0" exit /b 0
cl /nologo /std:c11 /W4 /WX /O2 /MD /D_CRT_SECURE_NO_WARNINGS /Isrc/libs ^
 /Fo:"%RGM_OUT%\\" /Fd:"%RGM_OUT%\arena_perf.pdb" /Fe:"%RGM_OUT%\arena_perf.exe" ^
 src/libs/rg_memory/tests/arena_perf.c src/libs/rg_memory/src/rg_arena.c
if errorlevel 1 exit /b 1
"%RGM_OUT%\arena_perf.exe"
exit /b %errorlevel%
