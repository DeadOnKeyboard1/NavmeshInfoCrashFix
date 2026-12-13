@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM ============================================================================
REM  NavmeshInfoCrashFix - Full Release Build, Test & Packaging Script
REM  Discovers _toolchain dynamically via SKSE_TOOLCHAIN_ROOT / TOOLCHAIN_ROOT /
REM  relative ..\_toolchain / %USERPROFILE%\Desktop\Skyrim fixes\_toolchain:
REM      - CMake:           cmake-3.31.8\cmake-3.31.8-windows-x86_64\bin
REM      - Ninja:           ninja-1.12.1 (fallback: ninja)
REM      - CommonLibSSE-NG: CommonLibSSE-NG-v19.0.0
REM      - vcpkg:           vcpkg (triplet: x64-windows-static-md)
REM      - vcpkg caches:    vcpkg-downloads & vcpkg-binary-cache
REM
REM  Automatically writes a diagnostic crash log on any failure:
REM    build-logs\crash_YYYY-MM-DD_HH-MM-SS.log  (and build-logs\last_crash.log)
REM
REM  Usage:
REM    build.bat                -> Configure, build, run unit tests & package ZIP
REM    build.bat clean          -> Clean build directory first, then full build
REM    build.bat --nopause      -> Skip final pause (for CI / scripts)
REM ============================================================================

if defined _NICF_INNER goto :inner_main

REM ----------------------------------------------------------------------------
REM  Outer logging wrapper: live console output + UTF-8 log + crash log creation
REM ----------------------------------------------------------------------------
pushd "%~dp0" || exit /b 1

set "WRAP_NO_PAUSE=0"
for %%A in (%*) do (
    if /i "%%~A"=="--nopause" set "WRAP_NO_PAUSE=1"
)

set "LOG_DIR=%CD%\build-logs"
if not exist "!LOG_DIR!" mkdir "!LOG_DIR!"

set "STAMP=unknown"
for /f "usebackq delims=" %%T in (`powershell -NoProfile -Command "Get-Date -Format 'yyyy-MM-dd_HH-mm-ss'"`) do (
    set "STAMP=%%T"
)

set "TEMP_LOG=!LOG_DIR!\running_!STAMP!.log"
set "CRASH_LOG=!LOG_DIR!\crash_!STAMP!.log"
set "LAST_CRASH_LOG=!LOG_DIR!\last_crash.log"
set "LAST_BUILD_LOG=!LOG_DIR!\last_build.log"

set "_NICF_INNER=1"
set "NICF_SCRIPT=%~f0"
set "NICF_ARGS=%*"

powershell -NoProfile -ExecutionPolicy Bypass -Command ^
    "$ErrorActionPreference = 'Continue';" ^
    "$enc = New-Object System.Text.UTF8Encoding($false);" ^
    "$sw = New-Object System.IO.StreamWriter($env:TEMP_LOG, $false, $enc);" ^
    "$sw.AutoFlush = $true;" ^
    "$cmdLine = 'call \"' + $env:NICF_SCRIPT + '\" ' + $env:NICF_ARGS;" ^
    "try {" ^
    "  & cmd.exe /d /c $cmdLine 2>&1 | ForEach-Object {" ^
    "    $line = $_.ToString();" ^
    "    Write-Host $line;" ^
    "    $sw.WriteLine($line)" ^
    "  };" ^
    "  $rc = $LASTEXITCODE" ^
    "} finally {" ^
    "  $sw.Dispose()" ^
    "};" ^
    "exit $rc"

set "BUILD_RC=!ERRORLEVEL!"

if "!BUILD_RC!"=="0" (
    if exist "!TEMP_LOG!" move /y "!TEMP_LOG!" "!LAST_BUILD_LOG!" >nul 2>&1
) else (
    if exist "!TEMP_LOG!" (
        move /y "!TEMP_LOG!" "!CRASH_LOG!" >nul 2>&1
        copy /y "!CRASH_LOG!" "!LAST_CRASH_LOG!" >nul 2>&1
        echo.
        echo ============================================================================
        echo  CRASH LOG CREATED ^(exit code !BUILD_RC!^)
        echo ============================================================================
        echo  File:   !CRASH_LOG!
        echo  Latest: !LAST_CRASH_LOG!
        echo  Send this file for troubleshooting.
        echo ============================================================================
    ) else (
        echo [ERROR] Build failed with exit code !BUILD_RC! ^(no log file captured^).
    )
)

popd
if "!WRAP_NO_PAUSE!"=="0" if /i not "!cmdcmdline!"=="!cmdcmdline:/c=!" pause
exit /b !BUILD_RC!

REM ============================================================================
REM  Inner build execution
REM ============================================================================
:inner_main
pushd "%~dp0" || exit /b 1

set "DO_CLEAN=0"

:parse_args
if "%~1"=="" goto :args_done
if /i "%~1"=="clean" set "DO_CLEAN=1"
if /i "%~1"=="--clean" set "DO_CLEAN=1"
shift
goto :parse_args

:args_done
set "PF86=%ProgramFiles(x86)%"
set "BUILD_DIR=%CD%\build\relwithdebinfo"
set "DIST_DIR=%CD%\dist"
set "STAGE_DIR=%DIST_DIR%\NavmeshInfoCrashFix"
set "FAILED_STEP=init"
if not exist "%BUILD_DIR%\tmp" mkdir "%BUILD_DIR%\tmp" >nul 2>&1
set "TMP=%BUILD_DIR%\tmp"
set "TEMP=%BUILD_DIR%\tmp"

REM Determine _toolchain root (ENV override -> relative discovery -> USERPROFILE fallback)
if not defined TOOLCHAIN_ROOT if defined SKSE_TOOLCHAIN_ROOT set "TOOLCHAIN_ROOT=%SKSE_TOOLCHAIN_ROOT%"
if defined TOOLCHAIN_ROOT (
    if not exist "!TOOLCHAIN_ROOT!" set "TOOLCHAIN_ROOT="
)
if not defined TOOLCHAIN_ROOT if exist "!CD!\..\_toolchain" (
    for %%I in ("!CD!\..\_toolchain") do set "TOOLCHAIN_ROOT=%%~fI"
)
if not defined TOOLCHAIN_ROOT if exist "!CD!\..\..\_toolchain" (
    for %%I in ("!CD!\..\..\_toolchain") do set "TOOLCHAIN_ROOT=%%~fI"
)
if not defined TOOLCHAIN_ROOT if exist "!CD!\_toolchain" set "TOOLCHAIN_ROOT=!CD!\_toolchain"
if not defined TOOLCHAIN_ROOT if defined USERPROFILE if exist "!USERPROFILE!\Desktop\Skyrim fixes\_toolchain" (
    set "TOOLCHAIN_ROOT=!USERPROFILE!\Desktop\Skyrim fixes\_toolchain"
)

echo ============================================================================
echo  NavmeshInfoCrashFix - Automated Flat-Rim x64 Build ^& Package
echo ============================================================================
echo  Timestamp:   !DATE! !TIME!
echo  Project Dir: !CD!
if defined TOOLCHAIN_ROOT echo  Toolchain:   !TOOLCHAIN_ROOT!
echo.

REM ----------------------------------------------------------------------------
REM  1. Locate and initialize Visual Studio x64 MSVC toolchain (VS 2022 / 2026)
REM ----------------------------------------------------------------------------
set "FAILED_STEP=1_msvc_init"
set "VS_PATH="
where cl.exe >nul 2>&1
if not errorlevel 1 goto :msvc_ready

set "VSWHERE=!PF86!\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "!VSWHERE!" (
    echo [ERROR] vswhere.exe not found and cl.exe is not in PATH.
    echo         Please install Visual Studio 2022/2026 with the C++ desktop workload.
    goto :fail
)

for /f "usebackq delims=" %%I in (`"!VSWHERE!" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
    set "VS_PATH=%%I"
)

if not defined VS_PATH (
    echo [ERROR] No Visual Studio installation with MSVC x64 tools was found.
    goto :fail
)

set "VCVARS=!VS_PATH!\VC\Auxiliary\Build\vcvars64.bat"
if not exist "!VCVARS!" (
    echo [ERROR] vcvars64.bat not found at: !VCVARS!
    goto :fail
)

echo [1/6] Initializing MSVC x64 environment from:
echo       !VS_PATH!
call "!VCVARS!" >nul
if errorlevel 1 (
    echo [ERROR] Failed to initialize MSVC x64 environment.
    goto :fail
)

:msvc_ready
echo [1/6] MSVC x64 toolchain ready.

REM ----------------------------------------------------------------------------
REM  2. Wire exact paths from _toolchain (CMake 3.31.8, Ninja 1.12.1, vcpkg,
REM     vcpkg binary/downloads cache, CommonLibSSE-NG v19.0.0)
REM ----------------------------------------------------------------------------
set "FAILED_STEP=2_toolchain_discovery"
set "TC_CMAKE_BIN="
set "TC_NINJA_BIN="
set "VCPKG_DIR="
set "VCPKG_TOOLCHAIN="
set "COMMONLIB_DIR="
set "VCPKG_TRIPLET=x64-windows-static-md"
set "VCPKG_HOST_TRIPLET=x64-windows"

if not defined TOOLCHAIN_ROOT goto :fallback_discovery

REM -- CMake (exact nested path in _toolchain)
if exist "!TOOLCHAIN_ROOT!\cmake-3.31.8\cmake-3.31.8-windows-x86_64\bin\cmake.exe" (
    set "TC_CMAKE_BIN=!TOOLCHAIN_ROOT!\cmake-3.31.8\cmake-3.31.8-windows-x86_64\bin"
) else if exist "!TOOLCHAIN_ROOT!\cmake\bin\cmake.exe" (
    set "TC_CMAKE_BIN=!TOOLCHAIN_ROOT!\cmake\bin"
)
if defined TC_CMAKE_BIN set "PATH=!TC_CMAKE_BIN!;!PATH!"

REM -- Ninja (exact paths in _toolchain)
if exist "!TOOLCHAIN_ROOT!\ninja-1.12.1\ninja.exe" (
    set "TC_NINJA_BIN=!TOOLCHAIN_ROOT!\ninja-1.12.1"
) else if exist "!TOOLCHAIN_ROOT!\ninja\ninja.exe" (
    set "TC_NINJA_BIN=!TOOLCHAIN_ROOT!\ninja"
)
if defined TC_NINJA_BIN set "PATH=!TC_NINJA_BIN!;!PATH!"

REM -- vcpkg + shared downloads & binary cache in _toolchain
if exist "!TOOLCHAIN_ROOT!\vcpkg\scripts\buildsystems\vcpkg.cmake" (
    set "VCPKG_DIR=!TOOLCHAIN_ROOT!\vcpkg"
    set "VCPKG_ROOT=!VCPKG_DIR!"
    set "VCPKG_TOOLCHAIN=!VCPKG_DIR!\scripts\buildsystems\vcpkg.cmake"
    set "VCPKG_DISABLE_METRICS=1"
    if exist "!VCPKG_DIR!\vcpkg.exe" set "PATH=!VCPKG_DIR!;!PATH!"
)
if exist "!TOOLCHAIN_ROOT!\vcpkg-downloads" (
    set "VCPKG_DOWNLOADS=!TOOLCHAIN_ROOT!\vcpkg-downloads"
)
if exist "!TOOLCHAIN_ROOT!\vcpkg-binary-cache" (
    set "VCPKG_DEFAULT_BINARY_CACHE=!TOOLCHAIN_ROOT!\vcpkg-binary-cache"
)

REM -- CommonLibSSE-NG (pinned v19.0.0 -- avoid matching older CommonLibSSE-NG-* folders)
if exist "!TOOLCHAIN_ROOT!\CommonLibSSE-NG-v19.0.0\CMakeLists.txt" (
    set "COMMONLIB_DIR=!TOOLCHAIN_ROOT!\CommonLibSSE-NG-v19.0.0"
)

:fallback_discovery
REM Fallback to Visual Studio bundled CMake/Ninja if not found in _toolchain or PATH
if defined VS_PATH (
    where cmake.exe >nul 2>&1 || set "PATH=!VS_PATH!\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;!PATH!"
    where ninja.exe >nul 2>&1 || set "PATH=!VS_PATH!\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;!PATH!"
)

where cmake.exe >nul 2>&1
if errorlevel 1 (
    echo [ERROR] cmake.exe not found in _toolchain or PATH.
    goto :fail
)

where ninja.exe >nul 2>&1
if errorlevel 1 (
    echo [ERROR] ninja.exe not found in _toolchain or PATH.
    goto :fail
)

REM Fallback vcpkg detection
if not defined VCPKG_TOOLCHAIN if defined CMAKE_TOOLCHAIN_FILE if exist "!CMAKE_TOOLCHAIN_FILE!" set "VCPKG_TOOLCHAIN=!CMAKE_TOOLCHAIN_FILE!"
if not defined VCPKG_TOOLCHAIN if defined VCPKG_ROOT if exist "!VCPKG_ROOT!\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=!VCPKG_ROOT!\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if exist "C:\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=C:\vcpkg\scripts\buildsystems\vcpkg.cmake"
if not defined VCPKG_TOOLCHAIN if defined VS_PATH if exist "!VS_PATH!\VC\vcpkg\scripts\buildsystems\vcpkg.cmake" set "VCPKG_TOOLCHAIN=!VS_PATH!\VC\vcpkg\scripts\buildsystems\vcpkg.cmake"

REM Fallback CommonLibSSE-NG detection
if not defined COMMONLIB_DIR if defined COMMONLIB_ROOT if exist "!COMMONLIB_ROOT!\CMakeLists.txt" set "COMMONLIB_DIR=!COMMONLIB_ROOT!"
if not defined COMMONLIB_DIR if defined COMMONLIB_SSE_PATH if exist "!COMMONLIB_SSE_PATH!\CMakeLists.txt" set "COMMONLIB_DIR=!COMMONLIB_SSE_PATH!"
if not defined COMMONLIB_DIR if defined SKSE_COMMONLIB_SOURCE_ROOT if exist "!SKSE_COMMONLIB_SOURCE_ROOT!\CMakeLists.txt" set "COMMONLIB_DIR=!SKSE_COMMONLIB_SOURCE_ROOT!"
if not defined COMMONLIB_DIR if exist "!CD!\extern\CommonLibSSE-NG\CMakeLists.txt" set "COMMONLIB_DIR=!CD!\extern\CommonLibSSE-NG"

if not defined COMMONLIB_DIR (
    echo [ERROR] CommonLibSSE-NG-v19.0.0 not found at "!TOOLCHAIN_ROOT!\CommonLibSSE-NG-v19.0.0".
    goto :fail
)
if not defined VCPKG_TOOLCHAIN (
    echo [ERROR] vcpkg.cmake not found at "!TOOLCHAIN_ROOT!\vcpkg\scripts\buildsystems\vcpkg.cmake".
    goto :fail
)

echo [2/6] Resolved build tools ^& dependencies:
for /f "delims=" %%I in ('where cmake.exe') do (
    echo       CMake:           %%I
    goto :shown_cmake
)
:shown_cmake
for /f "delims=" %%I in ('where ninja.exe') do (
    echo       Ninja:           %%I
    goto :shown_ninja
)
:shown_ninja
echo       vcpkg toolchain: !VCPKG_TOOLCHAIN!
echo       vcpkg triplet:   !VCPKG_TRIPLET! ^(host: !VCPKG_HOST_TRIPLET!^)
if defined VCPKG_DOWNLOADS echo       vcpkg downloads: !VCPKG_DOWNLOADS!
if defined VCPKG_DEFAULT_BINARY_CACHE echo       vcpkg bincache:  !VCPKG_DEFAULT_BINARY_CACHE!
echo       CommonLibSSE-NG: !COMMONLIB_DIR!

REM ----------------------------------------------------------------------------
REM  3. Optional/stale clean & CMake configure
REM ----------------------------------------------------------------------------
set "FAILED_STEP=3_cmake_configure"
echo.
if "!DO_CLEAN!"=="0" if exist "!BUILD_DIR!\CMakeCache.txt" (
    powershell -NoProfile -Command "$c = Get-Content -LiteralPath '!BUILD_DIR!\CMakeCache.txt' -Raw; if ($c -match 'CMAKE_HOME_DIRECTORY:INTERNAL=(.+)') { $cached = [IO.Path]::GetFullPath($Matches[1].Trim()); $curr = [IO.Path]::GetFullPath('!CD!'); if (-not [string]::Equals($cached, $curr, [StringComparison]::OrdinalIgnoreCase)) { Write-Host ('[3/6] Detected relocated workspace cache (' + $cached + '); forcing clean reconfigure.'); exit 2 } }"
    if "!ERRORLEVEL!"=="2" set "DO_CLEAN=1"
)
if "!DO_CLEAN!"=="1" if exist "!BUILD_DIR!" (
    echo [3/6] Cleaning existing build directory: !BUILD_DIR!
    rmdir /s /q "!BUILD_DIR!"
)

echo [3/6] Configuring CMake preset ^(build-relwithdebinfo^)...
cmake --preset build-relwithdebinfo ^
    "-DCMAKE_TOOLCHAIN_FILE=!VCPKG_TOOLCHAIN!" ^
    "-DVCPKG_TARGET_TRIPLET=!VCPKG_TRIPLET!" ^
    "-DVCPKG_HOST_TRIPLET=!VCPKG_HOST_TRIPLET!" ^
    "-DCOMMONLIB_ROOT=!COMMONLIB_DIR!"
if errorlevel 1 (
    echo [ERROR] CMake configure failed.
    goto :fail
)

REM ----------------------------------------------------------------------------
REM  4. Build plugin + host unit tests
REM ----------------------------------------------------------------------------
set "FAILED_STEP=4_cmake_build"
echo.
echo [4/6] Building NavmeshInfoCrashFix ^& NavmeshGuardTests...
cmake --build --preset relwithdebinfo --parallel
if errorlevel 1 (
    echo [ERROR] Build failed.
    goto :fail
)

REM ----------------------------------------------------------------------------
REM  5. Run standalone host unit tests
REM ----------------------------------------------------------------------------
set "FAILED_STEP=5_ctest"
echo.
echo [5/6] Running CTest unit tests...
ctest --test-dir "!BUILD_DIR!" --output-on-failure
if errorlevel 1 (
    echo [ERROR] Unit tests failed. Aborting packaging.
    goto :fail
)

REM ----------------------------------------------------------------------------
REM  6. Stage release folder & create mod-manager-ready ZIP archive
REM ----------------------------------------------------------------------------
set "FAILED_STEP=6_packaging"
echo.
echo [6/6] Staging release files and creating ZIP package...

set "MOD_VERSION=1.0.0"
for /f "usebackq delims=" %%V in (`powershell -NoProfile -Command "$m = Select-String -Path 'CMakeLists.txt' -Pattern 'VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)' | Select-Object -First 1; if ($m) { $m.Matches[0].Groups[1].Value }"`) do (
    set "MOD_VERSION=%%V"
)

if not exist "!BUILD_DIR!\NavmeshInfoCrashFix.dll" (
    echo [ERROR] Built DLL missing: !BUILD_DIR!\NavmeshInfoCrashFix.dll
    goto :fail
)

if exist "!STAGE_DIR!" rmdir /s /q "!STAGE_DIR!"
mkdir "!STAGE_DIR!\SKSE\Plugins" || goto :fail

copy /y "!BUILD_DIR!\NavmeshInfoCrashFix.dll" "!STAGE_DIR!\SKSE\Plugins\" >nul || goto :fail
if exist "!BUILD_DIR!\NavmeshInfoCrashFix.pdb" (
    if not exist "!DIST_DIR!\symbols" mkdir "!DIST_DIR!\symbols" >nul 2>&1
    copy /y "!BUILD_DIR!\NavmeshInfoCrashFix.pdb" "!DIST_DIR!\symbols\NavmeshInfoCrashFix.pdb" >nul 2>&1
    copy /y "!BUILD_DIR!\NavmeshInfoCrashFix.pdb" "!STAGE_DIR!\SKSE\Plugins\" >nul || goto :fail
)

if exist "!BUILD_DIR!\NavmeshInfoCrashFix.ini" (
    copy /y "!BUILD_DIR!\NavmeshInfoCrashFix.ini" "!STAGE_DIR!\SKSE\Plugins\" >nul
) else if exist "!CD!\NavmeshInfoCrashFix.ini" (
    copy /y "!CD!\NavmeshInfoCrashFix.ini" "!STAGE_DIR!\SKSE\Plugins\" >nul
)

if exist "!CD!\LICENSE"       copy /y "!CD!\LICENSE"       "!STAGE_DIR!\" >nul
if exist "!CD!\EXCEPTIONS.md" copy /y "!CD!\EXCEPTIONS.md" "!STAGE_DIR!\" >nul
if exist "!CD!\NOTICE"        copy /y "!CD!\NOTICE"        "!STAGE_DIR!\" >nul
if exist "!CD!\README.md"     copy /y "!CD!\README.md"     "!STAGE_DIR!\" >nul

REM Privacy gate: ensure DLL is clean; if full PDB contains prebuilt dependency user-home paths,
REM generate a stripped distribution PDB via pdbcopy -p and run strict privacy verification.
set "PRIVACY_SCRIPT="
if defined TOOLCHAIN_ROOT if exist "!TOOLCHAIN_ROOT!\SKSEBuildStandard\validation\Test-ReleasePrivacy.ps1" (
    set "PRIVACY_SCRIPT=!TOOLCHAIN_ROOT!\SKSEBuildStandard\validation\Test-ReleasePrivacy.ps1"
)
set "PDBCOPY_EXE="
if defined TOOLCHAIN_ROOT if exist "!TOOLCHAIN_ROOT!\pdbcopy\pdbcopy.exe" (
    set "PDBCOPY_EXE=!TOOLCHAIN_ROOT!\pdbcopy\pdbcopy.exe"
)
if not defined PDBCOPY_EXE if exist "!PF86!\Windows Kits\10\Debuggers\x64\pdbcopy.exe" (
    set "PDBCOPY_EXE=!PF86!\Windows Kits\10\Debuggers\x64\pdbcopy.exe"
)
if not defined PDBCOPY_EXE (
    for /f "delims=" %%P in ('where pdbcopy.exe 2^>nul') do if not defined PDBCOPY_EXE set "PDBCOPY_EXE=%%P"
)

if not exist "!STAGE_DIR!\SKSE\Plugins\NavmeshInfoCrashFix.pdb" goto :after_pdb_privacy
set "PDB_HAS_LEAK=0"
if defined PRIVACY_SCRIPT (
    powershell -NoProfile -ExecutionPolicy Bypass -File "!PRIVACY_SCRIPT!" -Path "!STAGE_DIR!\SKSE\Plugins\NavmeshInfoCrashFix.pdb" >nul 2>&1
    if errorlevel 1 set "PDB_HAS_LEAK=1"
) else (
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$b=[IO.File]::ReadAllBytes($env:STAGE_DIR + '\SKSE\Plugins\NavmeshInfoCrashFix.pdb'); $p='(?i)([A-Z]:[\\/]Users[\\/][^\\/\x00\r\n]+[\\/]|/Users/[^/\x00\r\n]+/|/home/[^/\x00\r\n]+/)'; if ([regex]::IsMatch([Text.Encoding]::ASCII.GetString($b), $p) -or [regex]::IsMatch([Text.Encoding]::Unicode.GetString($b), $p)) { exit 1 }" >nul 2>&1
    if errorlevel 1 set "PDB_HAS_LEAK=1"
)
if "!PDB_HAS_LEAK!"=="1" (
    if not defined PDBCOPY_EXE (
        echo [ERROR] Staged PDB contains private user paths and pdbcopy.exe was not found.
        goto :fail
    )
    echo [6/6] Full PDB contains third-party dependency user paths; creating privacy-clean distribution PDB via pdbcopy...
    set "TMP_CLEAN_PDB=!STAGE_DIR!\SKSE\Plugins\NavmeshInfoCrashFix.clean.pdb"
    "!PDBCOPY_EXE!" "!STAGE_DIR!\SKSE\Plugins\NavmeshInfoCrashFix.pdb" "!TMP_CLEAN_PDB!" -p >nul
    if errorlevel 1 (
        echo [ERROR] pdbcopy failed while creating privacy-clean PDB.
        goto :fail
    )
    move /y "!TMP_CLEAN_PDB!" "!STAGE_DIR!\SKSE\Plugins\NavmeshInfoCrashFix.pdb" >nul || goto :fail
)
:after_pdb_privacy

set "ZIP_PATH=!DIST_DIR!\NavmeshInfoCrashFix-v!MOD_VERSION!.zip"
if exist "!ZIP_PATH!" del /f /q "!ZIP_PATH!"

powershell -NoProfile -ExecutionPolicy Bypass -Command "Compress-Archive -Path (Join-Path $env:STAGE_DIR '*') -DestinationPath $env:ZIP_PATH -Force"
if errorlevel 1 (
    echo [ERROR] Failed to create release ZIP archive.
    goto :fail
)

if defined PRIVACY_SCRIPT (
    echo [6/6] Validating release archive privacy with Test-ReleasePrivacy.ps1...
    powershell -NoProfile -ExecutionPolicy Bypass -File "!PRIVACY_SCRIPT!" -Path "!ZIP_PATH!"
    if errorlevel 1 (
        del /f /q "!ZIP_PATH!" >nul 2>&1
        echo [ERROR] Privacy validation failed on generated release archive.
        goto :fail
    )
) else (
    echo [6/6] Validating staged release files for private user-home paths...
    powershell -NoProfile -ExecutionPolicy Bypass -Command "$p='(?i)([A-Z]:[\\/]Users[\\/][^\\/\x00\r\n]+[\\/]|/Users/[^/\x00\r\n]+/|/home/[^/\x00\r\n]+/)'; foreach ($f in Get-ChildItem -LiteralPath $env:STAGE_DIR -Recurse -File) { $b=[IO.File]::ReadAllBytes($f.FullName); if ([regex]::IsMatch([Text.Encoding]::ASCII.GetString($b), $p) -or [regex]::IsMatch([Text.Encoding]::Unicode.GetString($b), $p)) { Write-Error ('Privacy leak in ' + $f.Name); exit 1 } }"
    if errorlevel 1 (
        del /f /q "!ZIP_PATH!" >nul 2>&1
        echo [ERROR] Privacy validation failed on staged files.
        goto :fail
    )
)

echo.
echo ============================================================================
echo  BUILD ^& PACKAGING SUCCEEDED ^(v!MOD_VERSION!^)
echo ============================================================================
echo  DLL:     !BUILD_DIR!\NavmeshInfoCrashFix.dll
echo  PDB:     !BUILD_DIR!\NavmeshInfoCrashFix.pdb
echo  Staged:  !STAGE_DIR!\SKSE\Plugins\
echo  Archive: !ZIP_PATH!
echo ============================================================================

popd
exit /b 0

:fail
echo.
echo ============================================================================
echo  BUILD FAILED at step: !FAILED_STEP!
echo ============================================================================
echo.
echo ---------------- DIAGNOSTIC DUMP FOR TROUBLESHOOTING ----------------
echo  Project Dir:     !CD!
echo  Build Dir:       !BUILD_DIR!
echo  Toolchain Root:  !TOOLCHAIN_ROOT!
echo  VS Path:         !VS_PATH!
echo  VCPKG Root:      !VCPKG_ROOT!
echo  VCPKG Toolchain: !VCPKG_TOOLCHAIN!
echo  VCPKG Triplet:   !VCPKG_TRIPLET! ^(host: !VCPKG_HOST_TRIPLET!^)
echo  VCPKG Downloads: !VCPKG_DOWNLOADS!
echo  VCPKG BinCache:  !VCPKG_DEFAULT_BINARY_CACHE!
echo  CommonLib Dir:   !COMMONLIB_DIR!
echo.
echo [Tool Versions]
where cl.exe 2>&1
where cmake.exe 2>&1
where cmake.exe >nul 2>&1 && cmake --version 2>&1
where ninja.exe 2>&1
where ninja.exe >nul 2>&1 && ninja --version 2>&1
where git.exe 2>&1
echo.
if exist "!BUILD_DIR!\vcpkg-manifest-install.log" (
    echo [Last 80 lines of vcpkg-manifest-install.log]
    powershell -NoProfile -Command "Get-Content -Path (Join-Path $env:BUILD_DIR 'vcpkg-manifest-install.log') -Tail 80"
    echo.
)
if exist "!BUILD_DIR!\CMakeFiles\CMakeConfigureLog.yaml" (
    echo [Last 80 lines of CMakeConfigureLog.yaml]
    powershell -NoProfile -Command "Get-Content -Path (Join-Path $env:BUILD_DIR 'CMakeFiles\CMakeConfigureLog.yaml') -Tail 80"
    echo.
)
echo ---------------- END DIAGNOSTIC DUMP ----------------

popd
exit /b 1