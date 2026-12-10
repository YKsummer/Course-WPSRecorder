param(
    [string]$BinDir = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
if ([string]::IsNullOrWhiteSpace($BinDir)) {
    $BinDir = Join-Path $RepoRoot "src/bin"
}

if (-not (Test-Path $BinDir)) {
    Write-Host "[GATE-03] SKIP: Binary directory not found ($BinDir)." -ForegroundColor Yellow
    exit 2
}

$Targets = Get-ChildItem -Path $BinDir -File | Where-Object {
    $_.Name -in @("wpsrecorder.exe", "wpsrecorder_cli.exe", "RecorderCore.dll")
}

if ($Targets.Count -eq 0) {
    Write-Host "[GATE-03] SKIP: No target binaries built yet in $BinDir." -ForegroundColor Yellow
    exit 2
}

$Dumpbin = Get-Command "dumpbin.exe" -ErrorAction SilentlyContinue
if (-not $Dumpbin) {
    $VsWhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $VsWhere) {
        $VsPath = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($VsPath) {
            $Found = Get-ChildItem -Path "$VsPath\VC\Tools\MSVC" -Filter "dumpbin.exe" -Recurse | Where-Object { $_.FullName -match "Hostx64\\x64" } | Select-Object -First 1
            if ($Found) { $Dumpbin = $Found.FullName }
        }
    }
}

if (-not $Dumpbin) {
    Write-Host "[GATE-03] SKIP: dumpbin.exe not found in PATH or VS installation." -ForegroundColor Yellow
    exit 2
}

$ForbiddenWin8PlusSymbols = @(
    "GetSystemTimePreciseAsFileTime",
    "SetWindowDisplayAffinity",
    "CreateDirect3D11DeviceFromDXGIDevice",
    "RoInitialize",
    "RoGetActivationFactory",
    "WindowsCreateString",
    "SetThreadDpiAwarenessContext",
    "GetDpiForWindow",
    "GetDpiForMonitor"
)

$Violations = @()
foreach ($Bin in $Targets) {
    Write-Host "[GATE-03] Scanning imports of $($Bin.Name) ..." -ForegroundColor Cyan
    $Imports = & $Dumpbin /imports $Bin.FullName 2>&1
    foreach ($Sym in $ForbiddenWin8PlusSymbols) {
        if ($Imports | Select-String -Pattern "\b$Sym\b") {
            $Violations += "$($Bin.Name) -> static import '$Sym'"
        }
    }
}

if ($Violations.Count -gt 0) {
    Write-Error "[GATE-03] FAIL: Win8+ static import symbols detected (breaks Win7 SP1):`n$($Violations -join "`n")"
    exit 1
}

Write-Host "[GATE-03] PASS: Zero Win8+ static import symbols found." -ForegroundColor Green
exit 0
