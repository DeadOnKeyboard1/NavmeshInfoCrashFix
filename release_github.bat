@echo off
setlocal EnableExtensions EnableDelayedExpansion
chcp 65001 >nul 2>&1

:: ============================================================================
::  NavmeshInfoCrashFix - GitHub Repo Sync & Release Automation
::  Repository: https://github.com/DeadOnKeyboard1/NavmeshInfoCrashFix
:: ============================================================================

set "PROJECT_DIR=%~dp0"
if "%PROJECT_DIR:~-1%"=="\" set "PROJECT_DIR=%PROJECT_DIR:~0,-1%"
cd /d "%PROJECT_DIR%" || exit /b 1

set "REPO_SLUG=DeadOnKeyboard1/NavmeshInfoCrashFix"
set "REPO_URL=https://github.com/%REPO_SLUG%.git"
set "BRANCH=main"
set "DIST_DIR=%PROJECT_DIR%\dist"
set "BUILD_DIR=%PROJECT_DIR%\build\relwithdebinfo"
set "LOG_DIR=%PROJECT_DIR%\logs"

if not exist "%LOG_DIR%" mkdir "%LOG_DIR%" >nul 2>&1
for /f %%I in ('powershell -NoProfile -Command "Get-Date -Format yyyy-MM-dd_HH-mm-ss"') do set "TS=%%I"
set "LOG_FILE=%LOG_DIR%\github_release_%TS%.log"
set "LAST_LOG=%LOG_DIR%\last_github_release.log"

call :log "============================================================================"
call :log " NavmeshInfoCrashFix - GitHub Repository Update & Release"
call :log "============================================================================"
call :log " Project Dir: %PROJECT_DIR%"
call :log " Repository:  %REPO_URL%"
call :log " Branch:      %BRANCH%"
call :log ""

:: ----------------------------------------------------------------------------
:: [1/6] Locate git and GitHub CLI (gh)
:: ----------------------------------------------------------------------------
call :log "[1/6] Checking git and GitHub CLI (gh)..."

set "GIT_EXE="
for /f "delims=" %%G in ('where git 2^>nul') do if not defined GIT_EXE set "GIT_EXE=%%G"
if not defined GIT_EXE if exist "C:\Program Files\Git\cmd\git.exe" set "GIT_EXE=C:\Program Files\Git\cmd\git.exe"
if not defined GIT_EXE (
    call :fail "1_tools" "git.exe wurde nicht gefunden. Bitte Git for Windows installieren."
    goto :done_fail
)

set "GH_EXE="
for /f "delims=" %%H in ('where gh 2^>nul') do if not defined GH_EXE set "GH_EXE=%%H"
if not defined GH_EXE if exist "C:\Program Files\GitHub CLI\gh.exe" set "GH_EXE=C:\Program Files\GitHub CLI\gh.exe"
if not defined GH_EXE if exist "%LOCALAPPDATA%\Programs\GitHub CLI\gh.exe" set "GH_EXE=%LOCALAPPDATA%\Programs\GitHub CLI\gh.exe"

call :log "      git: %GIT_EXE%"
if defined GH_EXE (
    call :log "      gh:  %GH_EXE%"
) else (
    call :log "      gh:  nicht gefunden (nur Git-Push moeglich, kein automatischer Release-Upload)"
)

:: ----------------------------------------------------------------------------
:: [2/6] Read project version from CMakeLists.txt
:: ----------------------------------------------------------------------------
call :log "[2/6] Reading version from CMakeLists.txt..."
if not exist "%PROJECT_DIR%\CMakeLists.txt" (
    call :fail "2_version" "CMakeLists.txt wurde im Projektordner nicht gefunden."
    goto :done_fail
)

set "VERSION="
for /f "usebackq delims=" %%V in (`powershell -NoProfile -Command "$c = Get-Content -Raw 'CMakeLists.txt'; if ($c -match '(?s)project\s*\(.*?VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { $Matches[1] }"`) do set "VERSION=%%V"
if not defined VERSION (
    call :fail "2_version" "Konnte VERSION in CMakeLists.txt nicht automatisch auslesen."
    goto :done_fail
)
set "TAG=v%VERSION%"
call :log "      Detected Version: %VERSION% (Tag: %TAG%)"

:: ----------------------------------------------------------------------------
:: [3/6] Ensure clean .gitignore and valid git repository / remote
:: ----------------------------------------------------------------------------
call :log "[3/6] Verifying .gitignore and git remote..."

if not exist "%PROJECT_DIR%\.gitignore" (
    (
        echo # Build ^& Toolchain outputs
        echo build/
        echo out/
        echo dist/
        echo logs/
        echo extern/
        echo vcpkg_installed/
        echo .vs/
        echo .cache/
        echo CMakeUserPresets.json
        echo.
        echo # Crash / Build logs ^& temporary archives
        echo *.log
        echo *.zip
        echo *.7z
        echo *.pdb
        echo *.dll
        echo *.exe
        echo *.obj
        echo *.pch
        echo *.idb
        echo *.tlog
    ) > "%PROJECT_DIR%\.gitignore"
    call :log "      Created default .gitignore."
)

if not exist "%PROJECT_DIR%\.git" (
    call :log "      Initializing new git repository on branch %BRANCH%..."
    "%GIT_EXE%" init -b "%BRANCH%" >> "%LOG_FILE%" 2>&1
    if errorlevel 1 (
        call :fail "3_git_init" "git init fehlgeschlagen."
        goto :done_fail
    )
)

set "CURR_ORIGIN="
for /f "delims=" %%R in ('"%GIT_EXE%" remote get-url origin 2^>nul') do set "CURR_ORIGIN=%%R"
if not defined CURR_ORIGIN (
    "%GIT_EXE%" remote add origin "%REPO_URL%" >> "%LOG_FILE%" 2>&1
    call :log "      Added remote origin: %REPO_URL%"
) else (
    if /i not "%CURR_ORIGIN%"=="%REPO_URL%" (
        "%GIT_EXE%" remote set-url origin "%REPO_URL%" >> "%LOG_FILE%" 2>&1
        call :log "      Updated remote origin to: %REPO_URL%"
    ) else (
        call :log "      Remote origin OK: %CURR_ORIGIN%"
    )
)

:: Ensure we are on the target branch
set "CURR_BRANCH="
for /f "delims=" %%B in ('"%GIT_EXE%" rev-parse --abbrev-ref HEAD 2^>nul') do set "CURR_BRANCH=%%B"
if defined CURR_BRANCH (
    if /i not "%CURR_BRANCH%"=="%BRANCH%" (
        if /i not "%CURR_BRANCH%"=="HEAD" (
            call :log "      Switching/renaming branch from %CURR_BRANCH% to %BRANCH%..."
            "%GIT_EXE%" branch -M "%BRANCH%" >> "%LOG_FILE%" 2>&1
        )
    )
)

:: ----------------------------------------------------------------------------
:: [4/6] Stage, review, commit and push changes to GitHub
:: ----------------------------------------------------------------------------
call :log "[4/6] Checking repository status..."
"%GIT_EXE%" add -A >> "%LOG_FILE%" 2>&1

echo.
echo --- Geaenderte / neue Dateien (git status -s) ---
"%GIT_EXE%" status -s
echo -------------------------------------------------
echo.

"%GIT_EXE%" diff --cached --quiet
if errorlevel 1 (
    set "DEFAULT_MSG=Release %TAG% - Visual Debugger, Pause Menu & Stability Fixes"
    echo(Standard Commit-Nachricht: !DEFAULT_MSG!
    set "USER_MSG="
    set /p "USER_MSG=Eigene Commit-Nachricht eingeben (oder ENTER fuer Standard): "
    if "!USER_MSG!"=="" (
        set "COMMIT_MSG=!DEFAULT_MSG!"
    ) else (
        set "COMMIT_MSG=!USER_MSG!"
    )
    call :log "      Committing: !COMMIT_MSG!"
    "%GIT_EXE%" commit -m "!COMMIT_MSG!" >> "%LOG_FILE%" 2>&1
    if errorlevel 1 (
        call :fail "4_git_commit" "git commit fehlgeschlagen. Pruefe user.name / user.email in git config."
        goto :done_fail
    )
) else (
    call :log "      Keine neuen Datei-Aenderungen zum Committen (Working Tree sauber)."
)

call :log "      Pushing branch %BRANCH% to origin..."
"%GIT_EXE%" push -u origin "%BRANCH%" >> "%LOG_FILE%" 2>&1
if errorlevel 1 (
    call :log "      Direkter Push abgelehnt - versuche git pull --rebase origin %BRANCH%..."
    "%GIT_EXE%" pull --rebase origin "%BRANCH%" >> "%LOG_FILE%" 2>&1
    if errorlevel 1 (
        call :fail "4_git_push" "git pull --rebase fehlgeschlagen (Konflikt oder fehlende Berechtigung)."
        goto :done_fail
    )
    "%GIT_EXE%" push -u origin "%BRANCH%" >> "%LOG_FILE%" 2>&1
    if errorlevel 1 (
        call :fail "4_git_push" "git push nach Rebase fehlgeschlagen."
        goto :done_fail
    )
)
call :log "      Branch %BRANCH% erfolgreich auf GitHub aktualisiert."

:: ----------------------------------------------------------------------------
:: [5/6] Optional: Create or update GitHub Release & upload ZIP asset
:: ----------------------------------------------------------------------------
echo.
set "DO_RELEASE=J"
set /p "DO_RELEASE=GitHub Release %TAG% erstellen/aktualisieren und ZIP hochladen? [J/n]: "
if /i "%DO_RELEASE%"=="n" goto :done_ok
if /i "%DO_RELEASE%"=="nein" goto :done_ok

if not defined GH_EXE (
    call :fail "5_gh_missing" "GitHub CLI (gh.exe) ist nicht installiert. Code wurde gepusht, aber Release konnte nicht erstellt werden."
    goto :done_fail
)

call :log "[5/6] Checking GitHub CLI authentication..."
"%GH_EXE%" auth status >> "%LOG_FILE%" 2>&1
if errorlevel 1 (
    call :fail "5_gh_auth" "GitHub CLI ist nicht angemeldet. Bitte einmalig 'gh auth login' ausfuehren."
    goto :done_fail
)

:: Find release ZIP in dist\ (prefer matching version, otherwise newest zip in dist\)
set "ASSET_ZIP="
if exist "%DIST_DIR%" (
    for /f "delims=" %%Z in ('dir /b /a-d /o-d "%DIST_DIR%\*NavmeshInfoCrashFix*%VERSION%*.zip" 2^>nul') do (
        if not defined ASSET_ZIP set "ASSET_ZIP=%DIST_DIR%\%%Z"
    )
    if not defined ASSET_ZIP (
        for /f "delims=" %%Z in ('dir /b /a-d /o-d "%DIST_DIR%\*.zip" 2^>nul') do (
            if not defined ASSET_ZIP set "ASSET_ZIP=%DIST_DIR%\%%Z"
        )
    )
)

:: Auto-package from build\relwithdebinfo if no ZIP exists in dist\ yet
if not defined ASSET_ZIP (
    if exist "%BUILD_DIR%\NavmeshInfoCrashFix.dll" (
        call :log "      Kein ZIP in dist\ gefunden - erstelle Release-Paket aus %BUILD_DIR%..."
        if not exist "%DIST_DIR%" mkdir "%DIST_DIR%" >nul 2>&1
        set "AUTO_STAGE=%DIST_DIR%\_stage_%TAG%"
        if exist "!AUTO_STAGE!" rmdir /s /q "!AUTO_STAGE!"
        mkdir "!AUTO_STAGE!\SKSE\Plugins" >nul 2>&1
        copy /y "%BUILD_DIR%\NavmeshInfoCrashFix.dll" "!AUTO_STAGE!\SKSE\Plugins\" >nul
        if exist "%BUILD_DIR%\NavmeshInfoCrashFix.pdb" copy /y "%BUILD_DIR%\NavmeshInfoCrashFix.pdb" "!AUTO_STAGE!\SKSE\Plugins\" >nul
        if exist "%BUILD_DIR%\NavmeshInfoCrashFix.ini" (
            copy /y "%BUILD_DIR%\NavmeshInfoCrashFix.ini" "!AUTO_STAGE!\SKSE\Plugins\" >nul
        ) else if exist "%PROJECT_DIR%\NavmeshInfoCrashFix.ini" (
            copy /y "%PROJECT_DIR%\NavmeshInfoCrashFix.ini" "!AUTO_STAGE!\SKSE\Plugins\" >nul
        )
        set "ASSET_ZIP=%DIST_DIR%\NavmeshInfoCrashFix-%TAG%-FlatRim.zip"
        if exist "!ASSET_ZIP!" del /f /q "!ASSET_ZIP!"
        powershell -NoProfile -Command "Compress-Archive -Path '!AUTO_STAGE!\*' -DestinationPath '!ASSET_ZIP!' -Force" >> "%LOG_FILE%" 2>&1
        rmdir /s /q "!AUTO_STAGE!" >nul 2>&1
        if not exist "!ASSET_ZIP!" set "ASSET_ZIP="
    )
)

if not defined ASSET_ZIP (
    call :log "      WARNUNG: Kein Release-ZIP in dist\ oder build\relwithdebinfo\ gefunden (erstelle Release ohne ZIP-Asset)."
    goto :after_asset_check
)
powershell -NoProfile -ExecutionPolicy Bypass -Command "$tmp = Join-Path ([IO.Path]::GetTempPath()) ('nicf-privacy-' + [Guid]::NewGuid().ToString('N')); try { Expand-Archive -LiteralPath $env:ASSET_ZIP -DestinationPath $tmp -Force; $p='(?i)([A-Z]:[\\/]Users[\\/][^\\/\x00\r\n]+[\\/]|/Users/[^/\x00\r\n]+/|/home/[^/\x00\r\n]+/)'; foreach ($f in Get-ChildItem -LiteralPath $tmp -Recurse -File) { $b=[IO.File]::ReadAllBytes($f.FullName); if ([regex]::IsMatch([Text.Encoding]::ASCII.GetString($b), $p) -or [regex]::IsMatch([Text.Encoding]::Unicode.GetString($b), $p)) { Write-Error ('Privacy check failed on ' + $f.Name); exit 1 } } } finally { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Recurse -Force } }"
if errorlevel 1 (
    call :fail "5_privacy" "Release ZIP enthaelt private Benutzerpfade und darf nicht hochgeladen werden."
    goto :done_fail
)
call :log "      Release Asset: !ASSET_ZIP!"
:after_asset_check

:: Create/update annotated tag on current HEAD and force-push tag to origin
call :log "[6/6] Syncing tag %TAG% and publishing GitHub Release..."
"%GIT_EXE%" tag -f -a "%TAG%" -m "NavmeshInfoCrashFix %TAG%" >> "%LOG_FILE%" 2>&1
"%GIT_EXE%" push -f origin "%TAG%" >> "%LOG_FILE%" 2>&1
if errorlevel 1 (
    call :fail "6_git_tag" "Push von Tag %TAG% fehlgeschlagen."
    goto :done_fail
)

"%GH_EXE%" release view "%TAG%" --repo "%REPO_SLUG%" >nul 2>&1
if errorlevel 1 (
    call :log "      Creating new GitHub Release %TAG%..."
    if defined ASSET_ZIP (
        "%GH_EXE%" release create "%TAG%" "!ASSET_ZIP!" --repo "%REPO_SLUG%" --title "NavmeshInfoCrashFix %TAG%" --generate-notes >> "%LOG_FILE%" 2>&1
    ) else (
        "%GH_EXE%" release create "%TAG%" --repo "%REPO_SLUG%" --title "NavmeshInfoCrashFix %TAG%" --generate-notes >> "%LOG_FILE%" 2>&1
    )
    if errorlevel 1 (
        call :fail "6_gh_create" "gh release create fuer %TAG% fehlgeschlagen."
        goto :done_fail
    )
) else (
    call :log "      Updating existing GitHub Release %TAG%..."
    "%GH_EXE%" release edit "%TAG%" --repo "%REPO_SLUG%" --title "NavmeshInfoCrashFix %TAG%" >> "%LOG_FILE%" 2>&1
    if defined ASSET_ZIP (
        "%GH_EXE%" release upload "%TAG%" "!ASSET_ZIP!" --repo "%REPO_SLUG%" --clobber >> "%LOG_FILE%" 2>&1
        if errorlevel 1 (
            call :fail "6_gh_upload" "gh release upload (--clobber) fuer %TAG% fehlgeschlagen."
            goto :done_fail
        )
    )
)

:done_ok
call :log ""
call :log "============================================================================"
call :log " FERTIG - Repo & Release erfolgreich aktualisiert (%TAG%)"
call :log " URL: https://github.com/%REPO_SLUG%"
call :log "============================================================================"
copy /y "%LOG_FILE%" "%LAST_LOG%" >nul 2>&1
echo.
pause
exit /b 0

:done_fail
copy /y "%LOG_FILE%" "%LAST_LOG%" >nul 2>&1
echo.
echo [ERROR] Siehe Log-Datei: %LOG_FILE%
echo.
pause
exit /b 1

:log
set "LOG_LINE=%~1"
if not defined LOG_LINE (
    echo.
    echo.>> "%LOG_FILE%"
) else (
    echo(!LOG_LINE!
    echo(!LOG_LINE!>> "%LOG_FILE%"
)
exit /b 0

:fail
call :log ""
call :log "============================================================================"
call :log " FEHLER bei Schritt: %~1"
call :log " Grund: %~2"
call :log "============================================================================"
exit /b 1
