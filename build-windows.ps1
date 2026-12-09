# One-run Windows build for Morse Skimmer, feat/transcript-resize branch.
# Save this in the morseskimmer repo folder, then in PowerShell run:
#   Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass
#   .\build-windows.ps1
# It pulls the latest branch, then does the build inside MSYS2 UCRT64.
# The repo README says MINGW64, but current MSYS2 no longer ships
# wxwidgets3.2-msw for mingw64, only for ucrt64, so MINGW64 cannot find
# that package even with up-to-date databases. UCRT64 uses the same GCC
# toolchain and the same wxWidgets 3.2 layout, so the meson build works
# unchanged there. It stops on the first failure. The finished app is
# build-windows\MorseSkimmer.exe.
# Needs: git, PowerShell, and MSYS2 installed at C:\msys64 (https://www.msys2.org/).
# The build itself uses wxWidgets 3.2 from MSYS2, which is the version
# this code needs. Do not run this in a plain cmd window or in the
# MSYS2 shell itself; run it in PowerShell and it opens MSYS2 for you.
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $PSScriptRoot

Write-Host 'Branch:'
git branch --show-current
git fetch origin
git switch feat/transcript-resize
git pull --ff-only

$msys2 = 'C:\msys64'
$msysShell = Join-Path $msys2 'msys2_shell.cmd'
if (-not (Test-Path -LiteralPath $msysShell)) {
    throw 'MSYS2 was not found at C:\msys64. Install it from https://www.msys2.org/ first, then run this script again.'
}

# The MSYS2 commands, written to a file in the repo folder so the
# quoting stays simple. The repo path may contain spaces (for example
# a Google Drive folder), so the PowerShell side converts it to an
# MSYS path like /C/Users/name/... before handing it to bash.
$msysScript = Join-Path $PSScriptRoot 'build-windows-msys.sh'
@'
set -e
pacman -Sy --noconfirm
pacman -S --needed --noconfirm git mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-meson mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-fftw mingw-w64-ucrt-x86_64-portaudio mingw-w64-ucrt-x86_64-cairo mingw-w64-ucrt-x86_64-wxwidgets3.2-msw mingw-w64-ucrt-x86_64-boost
rm -rf build-windows
meson setup build-windows --buildtype=release -Dprefer_static=true -Dwx_prefix="$(cygpath -m "$MINGW_PREFIX")"
meson compile -C build-windows
meson test -C build-windows --print-errorlogs
'@ | Set-Content -LiteralPath $msysScript -Encoding ascii -NoNewline

$repoPath = $PSScriptRoot -replace '^([A-Za-z]):', '/$1' -replace '\\', '/'
$bashCommand = "cd '$repoPath' && bash ./build-windows-msys.sh"
# Use msys2_shell.cmd with -ucrt64, not bash.exe directly. Calling bash
# on its own does not set the environment, so $MINGW_PREFIX is wrong and
# meson cannot find the toolchain.
& $msysShell -ucrt64 -defterm -no-start -c $bashCommand
if ($LASTEXITCODE -ne 0) {
    throw 'MSYS2 build failed. Paste the last error lines above this message back to me.'
}

$exe = Join-Path $PSScriptRoot 'build-windows\MorseSkimmer.exe'
if (-not (Test-Path -LiteralPath $exe)) {
    throw 'Build finished but build-windows\MorseSkimmer.exe was not found.'
}
Write-Host 'Done. Run the app with:'
Write-Host '.\build-windows\MorseSkimmer.exe'
