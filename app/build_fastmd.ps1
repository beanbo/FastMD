# FastMD build script — same manual MSVC+SDK env as BlazMD, bypassing VsDevCmd.bat issues
$msvc = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.44.35207"
$sdk  = "C:\Program Files (x86)\Windows Kits\10"

$env:INCLUDE = "$msvc\include;$sdk\Include\10.0.26100.0\ucrt;$sdk\Include\10.0.26100.0\um;$sdk\Include\10.0.26100.0\shared"
$env:LIB = "$msvc\lib\x64;$sdk\Lib\10.0.26100.0\ucrt\x64;$sdk\Lib\10.0.26100.0\um\x64"
$ninja = "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"
$env:PATH = "$msvc\bin\Hostx64\x64;$sdk\bin\10.0.26100.0\x64;$ninja;$env:PATH"
$env:VSLANG = '1033'

Set-Location J:\poker\FastMD\app

$cmake = "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"

# Generate icon if needed
if (-not (Test-Path "res\fastmd.ico")) {
    python tools\make_icon.py 2>&1
}

# Configure
& $cmake -S . -B build\Release -G Ninja -DCMAKE_BUILD_TYPE=Release -DFASTMD_RUST=OFF -DFASTMD_SETUP=OFF -DFASTMD_FUZZ=OFF -DFASTMD_BENCH=OFF -DFASTMD_TESTS=OFF -DFASTMD_PREVIEW=OFF 2>&1
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }

# Build
& $cmake --build build\Release 2>&1
if ($LASTEXITCODE -ne 0) { throw "build failed" }

$exe = "build\Release\FastMD.exe"
Write-Host "built $exe ($((Get-Item $exe).Length) bytes)"
