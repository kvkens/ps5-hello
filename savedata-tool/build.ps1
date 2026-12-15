# PS5 savedata-tool build script
#
# Usage (inside the savedata-tool folder):
#     powershell -ExecutionPolicy Bypass -File build.ps1
#
# Builds main.c into savedata-tool.elf.

param(
    [string]$Source = "main.c",
    [string]$Output = "savedata-tool.elf"
)

$ErrorActionPreference = "Stop"

# Toolchain location (under D:\dev)
$DevRoot   = "D:\dev"
$ClangShim = Join-Path $DevRoot "clangshim"
$LlvmBin   = Join-Path $DevRoot "llvm-mingw-20240917-ucrt-x86_64\bin"
$SdkClang  = Join-Path $DevRoot "ps5-payload-sdk\win\prospero-clang.cmd"

foreach ($p in @($ClangShim, $LlvmBin, $SdkClang)) {
    if (-not (Test-Path $p)) {
        throw "Toolchain path not found: $p"
    }
}

Set-Location $PSScriptRoot

# clangshim must come before the llvm bin to bypass the llvm-mingw wrapper
$env:PATH = "$ClangShim;$LlvmBin;$env:PATH"

Write-Host "Building $Source -> $Output ..." -ForegroundColor Cyan
& $SdkClang -O2 -Wall -o $Output $Source
if ($LASTEXITCODE -ne 0) {
    throw "Build failed (exit $LASTEXITCODE)"
}

$f = Get-Item $Output
Write-Host ("Done: {0}  ({1:N0} bytes)" -f $f.Name, $f.Length) -ForegroundColor Green
