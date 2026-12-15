# PS5 payload 编译脚本
#
# 用法（在工程目录 ps5-hello 下）：
#     powershell -ExecutionPolicy Bypass -File build.ps1
#     powershell -ExecutionPolicy Bypass -File build.ps1 -Source main.c -Output hello.elf
#
# 默认把 main.c 编译成 hello.elf。

param(
    [string]$Source = "main.c",
    [string]$Output = "hello.elf"
)

$ErrorActionPreference = "Stop"

# 工具链位置（迁移到 D:\dev 后的路径）
$DevRoot   = "D:\dev"
$ClangShim = Join-Path $DevRoot "clangshim"
$LlvmBin   = Join-Path $DevRoot "llvm-mingw-20240917-ucrt-x86_64\bin"
$SdkClang  = Join-Path $DevRoot "ps5-payload-sdk\win\prospero-clang.cmd"

foreach ($p in @($ClangShim, $LlvmBin, $SdkClang)) {
    if (-not (Test-Path $p)) {
        throw "找不到工具链路径: $p"
    }
}

# 切到脚本所在目录（工程目录）
Set-Location $PSScriptRoot

# clangshim 必须排在 llvm bin 之前，绕开 llvm-mingw 的包装器
$env:PATH = "$ClangShim;$LlvmBin;$env:PATH"

Write-Host "编译 $Source -> $Output ..." -ForegroundColor Cyan
& $SdkClang -O2 -Wall -o $Output $Source
if ($LASTEXITCODE -ne 0) {
    throw "编译失败 (exit $LASTEXITCODE)"
}

$f = Get-Item $Output
Write-Host ("完成: {0}  ({1:N0} 字节)" -f $f.Name, $f.Length) -ForegroundColor Green
