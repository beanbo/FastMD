# Builds FastMD with CMake + Ninja (both ship with Visual Studio 2022) in an x64 MSVC environment.
# Usage: pwsh -File build.ps1 [-Config Release|Debug] [-Clean]
param(
    [ValidateSet('Release', 'Debug')][string]$Config = 'Release',
    [ValidateSet('MSVC', 'Clang')][string]$Compiler = 'MSVC',
    [string]$LlvmBin = $env:FASTMD_LLVM_BIN,
    [switch]$Cpp23,
    [switch]$Clean
)
$ErrorActionPreference = 'Stop'
$env:VSLANG = '1033'  # English compiler messages
Set-Location $PSScriptRoot
$msvc = Join-Path $PSScriptRoot 'tools\msvc.cmd'
$build = "build\$Config"
# Refresh a pre-1.5 configure once. A localized /showIncludes prefix in the old cache
# could cause Ninja to reuse object files compiled against an earlier App layout.
$dialect = if ($Cpp23) { '23' } else { '20' }
if ($Compiler -ne 'MSVC' -or $Cpp23) { $build = "build\${Compiler}${dialect}\$Config" }
$configure = @("-DFASTMD_CXX23=$(if ($Cpp23) { 'ON' } else { 'OFF' })",'-DCMAKE_EXPORT_COMPILE_COMMANDS=ON')
if ($Compiler -eq 'Clang') {
    if (!$LlvmBin) {
        $clang = Get-Command clang-cl.exe -ErrorAction SilentlyContinue
        if ($clang) { $LlvmBin = Split-Path -Parent $clang.Source }
    }
    foreach ($tool in 'clang-cl','lld-link','llvm-lib') {
        if (!$LlvmBin -or !(Test-Path -LiteralPath "$LlvmBin/$tool.exe" -PathType Leaf)) {
            throw 'Pass -LlvmBin with the directory containing clang-cl, lld-link and llvm-lib'
        }
    }
    $LlvmBin = (Resolve-Path -LiteralPath $LlvmBin).Path
    $configure += @("-DCMAKE_C_COMPILER=$LlvmBin/clang-cl.exe","-DCMAKE_CXX_COMPILER=$LlvmBin/clang-cl.exe",
                    "-DCMAKE_LINKER=$LlvmBin/lld-link.exe","-DCMAKE_AR=$LlvmBin/llvm-lib.exe")
}
$compile = @()
if ($Clean -or !(Test-Path "$build/.utf8-deps")) {
    $configure += '--fresh'
    if ($Clean -or (Test-Path "$build/build.ninja")) { $compile += '--clean-first' }
}
if (-not (Test-Path 'res\fastmd.ico')) { python tools\make_icon.py }
& $msvc cmake -S . -B $build -G Ninja "-DCMAKE_BUILD_TYPE=$Config" @configure
if ($LASTEXITCODE -ne 0) { throw 'cmake configure failed' }
& $msvc cmake --build $build @compile
if ($LASTEXITCODE -ne 0) { throw 'build failed' }
Set-Content -LiteralPath "$build/.utf8-deps" -Value '1'
$exe = Join-Path $PSScriptRoot "$build\FastMD.exe"
Write-Host "built $exe ($((Get-Item $exe).Length) bytes)"
