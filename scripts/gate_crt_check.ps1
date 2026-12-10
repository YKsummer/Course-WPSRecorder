param(
    [string]$BinDir = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
if ([string]::IsNullOrWhiteSpace($BinDir)) {
    $BinDir = Join-Path $RepoRoot "src/bin"
}

if (-not (Test-Path $BinDir)) {
    Write-Host "[GATE-04] SKIP: Binary directory not found ($BinDir)." -ForegroundColor Yellow
    exit 2
}

$ExeFiles = Get-ChildItem -Path $BinDir -Filter "*.exe" -File
if ($ExeFiles.Count -eq 0) {
    Write-Host "[GATE-04] SKIP: No executables present in $BinDir yet." -ForegroundColor Yellow
    exit 2
}

$RequiredRedist = @("vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll", "msvcp140_1.dll")
$Missing = @()
foreach ($Dll in $RequiredRedist) {
    if (-not (Test-Path (Join-Path $BinDir $Dll))) {
        $Missing += $Dll
    }
}

if ($Missing.Count -gt 0) {
    Write-Error "[GATE-04] FAIL: Missing MSVC runtime DLLs in $BinDir for Win7 deployment: $($Missing -join ', ')"
    exit 1
}

Write-Host "[GATE-04] PASS: MSVC runtime DLLs verified in $BinDir." -ForegroundColor Green
exit 0
