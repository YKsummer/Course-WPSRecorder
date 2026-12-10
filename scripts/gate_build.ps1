param(
    [string]$BuildDir = "build/wpsrecorder",
    [string]$Config = "Release",
    [switch]$RunTests,
    [switch]$DisableGuiCli
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")

$GuiOpt = if ($DisableGuiCli) { "OFF" } else { "ON" }
$CliOpt = if ($DisableGuiCli) { "OFF" } else { "ON" }

Write-Host "[GATE-01] Configuring CMake in $BuildDir ..." -ForegroundColor Cyan
cmake -S $RepoRoot -B $BuildDir -G "Visual Studio 17 2022" -A x64 `
    -DWPSRECORDER_BUILD_GUI=$GuiOpt `
    -DWPSRECORDER_BUILD_CLI=$CliOpt `
    -DWPSRECORDER_BUILD_TESTS=ON
if ($LASTEXITCODE -ne 0) {
    Write-Error "[GATE-01] FAIL: CMake configure failed (exit=$LASTEXITCODE)"
    exit 1
}

Write-Host "[GATE-01] Building ($Config) ..." -ForegroundColor Cyan
$BuildOutput = cmake --build $BuildDir --config $Config 2>&1
$BuildOutput | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) {
    Write-Error "[GATE-01] FAIL: Build failed (exit=$LASTEXITCODE)"
    exit 1
}

$NewWarnings = $BuildOutput | Select-String -Pattern "warning C4\d{3}:" | Where-Object { $_ -notmatch "third_party" }
if ($NewWarnings) {
    Write-Error "[GATE-01] FAIL: Compiler warnings detected:`n$($NewWarnings -join "`n")"
    exit 1
}
Write-Host "[GATE-01] PASS: Build succeeded with 0 warnings." -ForegroundColor Green

if ($RunTests) {
    Write-Host "[GATE-02] Running CTest suite ..." -ForegroundColor Cyan
    ctest --test-dir $BuildDir -C $Config --output-on-failure --no-tests=ignore
    if ($LASTEXITCODE -ne 0) {
        Write-Error "[GATE-02] FAIL: One or more unit tests failed."
        exit 1
    }
    Write-Host "[GATE-02] PASS: All CTest cases passed." -ForegroundColor Green
}

exit 0
