@echo off
setlocal EnableExtensions EnableDelayedExpansion

REM ============================================================================
REM  NavmeshInfoCrashFix - GitHub Repo Update & Release Upload Script
REM  Repository: https://github.com/DeadOnKeyboard1/NavmeshInfoCrashFix
REM  Requirements: git + GitHub CLI (gh) authenticated via "gh auth login"
REM ============================================================================

pushd "%~dp0" || exit /b 1

set "REPO_SLUG=DeadOnKeyboard1/NavmeshInfoCrashFix"
set "REPO_URL=https://github.com/%REPO_SLUG%.git"

echo ============================================================================
echo  NavmeshInfoCrashFix - GitHub Push ^& Release Upload
echo ============================================================================
echo.

REM 1. Check required tools (git + gh)
where git.exe >nul 2>&1
if errorlevel 1 (
    echo [ERROR] git.exe not found in PATH.
    goto :fail
)

where gh.exe >nul 2>&1
if errorlevel 1 (
    echo [ERROR] GitHub CLI ^(gh.exe^) not found in PATH.
    echo         Install with: winget install GitHub.cli
    echo         Then run:     gh auth login
    goto :fail
)

gh auth status >nul 2>&1
if errorlevel 1 (
    echo [ERROR] GitHub CLI is not logged in.
    echo         Run once in a terminal: gh auth login
    goto :fail
)

REM 2. Verify git repository & origin remote
if not exist ".git" (
    echo [ERROR] No .git directory found in: %CD%
    goto :fail
)

git remote get-url origin >nul 2>&1
if errorlevel 1 (
    echo [INFO] Adding remote origin: %REPO_URL%
    git remote add origin "%REPO_URL%" || goto :fail
)

REM 3. Detect version from CMakeLists.txt
set "MOD_VERSION="
if exist "CMakeLists.txt" (
    for /f "usebackq delims=" %%V in (`powershell -NoProfile -Command "$m = Select-String -Path 'CMakeLists.txt' -Pattern 'VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)' | Select-Object -First 1; if ($m) { $m.Matches[0].Groups[1].Value }"`) do (
        set "MOD_VERSION=%%V"
    )
)

if not defined MOD_VERSION (
    set /p "MOD_VERSION=Version (e.g. 2.0.0): "
)
if not defined MOD_VERSION (
    echo [ERROR] No version specified.
    goto :fail
)

set "TAG_NAME=v!MOD_VERSION!"
set "ZIP_PATH=%CD%\dist\NavmeshInfoCrashFix-!TAG_NAME!.zip"

echo  Repository : %REPO_SLUG%
echo  Version    : !MOD_VERSION! ^(Tag: !TAG_NAME!^)
echo  Archive    : !ZIP_PATH!
echo.

REM 4. Ensure release ZIP exists (optionally run build.bat)
if not exist "!ZIP_PATH!" (
    echo [WARN] Release archive not found: !ZIP_PATH!
    if exist "build.bat" (
        set /p "RUN_BUILD=Run build.bat now? [Y/n]: "
        if /i not "!RUN_BUILD!"=="n" (
            call "%CD%\build.bat" --nopause
            if errorlevel 1 goto :fail
        )
    )
)

if not exist "!ZIP_PATH!" (
    echo [ERROR] Release archive still missing: !ZIP_PATH!
    goto :fail
)

REM 5. Stage, commit & push changes
for /f "usebackq delims=" %%B in (`git rev-parse --abbrev-ref HEAD`) do set "BRANCH=%%B"
if not defined BRANCH set "BRANCH=main"

echo [1/3] Checking git status on branch !BRANCH!...
git add -A
git diff --cached --quiet
if errorlevel 1 (
    echo.
    git status --short
    echo.
    set "COMMIT_MSG="
    set /p "COMMIT_MSG=Commit message [Enter = Release !TAG_NAME!]: "
    if not defined COMMIT_MSG set "COMMIT_MSG=Release !TAG_NAME!"
    git commit -m "!COMMIT_MSG!"
    if errorlevel 1 goto :fail
) else (
    echo [INFO] Working tree clean; nothing new to commit.
)

echo.
echo [2/3] Pushing branch !BRANCH! to origin...
git push origin "!BRANCH!"
if errorlevel 1 goto :fail

REM 6. Create or update GitHub Release and upload ZIP
echo.
echo [3/3] Publishing GitHub Release !TAG_NAME!...
gh release view "!TAG_NAME!" --repo "%REPO_SLUG%" >nul 2>&1
if not errorlevel 1 (
    echo [INFO] Release !TAG_NAME! already exists. Uploading asset with --clobber...
    gh release upload "!TAG_NAME!" "!ZIP_PATH!" --repo "%REPO_SLUG%" --clobber
    if errorlevel 1 goto :fail
) else (
    if exist "%CD%\RELEASE_NOTES.md" (
        echo [INFO] Using RELEASE_NOTES.md for release description.
        gh release create "!TAG_NAME!" "!ZIP_PATH!" --repo "%REPO_SLUG%" --target "!BRANCH!" --title "NavmeshInfoCrashFix !TAG_NAME!" --notes-file "%CD%\RELEASE_NOTES.md"
    ) else (
        echo [INFO] Generating release notes automatically via GitHub.
        gh release create "!TAG_NAME!" "!ZIP_PATH!" --repo "%REPO_SLUG%" --target "!BRANCH!" --title "NavmeshInfoCrashFix !TAG_NAME!" --generate-notes
    )
    if errorlevel 1 goto :fail
)

echo.
echo ============================================================================
echo  SUCCESS! Repo updated ^& Release !TAG_NAME! published.
echo  URL: https://github.com/%REPO_SLUG%/releases/tag/!TAG_NAME!
echo ============================================================================
popd
if /i not "%cmdcmdline%"=="%cmdcmdline:/c=%" pause
exit /b 0

:fail
echo.
echo ============================================================================
echo  FAILED! See error message above.
echo ============================================================================
popd
if /i not "%cmdcmdline%"=="%cmdcmdline:/c=%" pause
exit /b 1