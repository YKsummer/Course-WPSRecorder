param(
    [string]$BinDir = ""
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
if ([string]::IsNullOrWhiteSpace($BinDir)) {
    $BinDir = Join-Path $RepoRoot "src/bin"
}

$CliExe = Join-Path $BinDir "wpsrecorder_cli.exe"
$GuiExe = Join-Path $BinDir "wpsrecorder.exe"
if (-not (Test-Path $CliExe) -and -not (Test-Path $GuiExe)) {
    Write-Host "[GATE-05] SKIP: wpsrecorder_cli.exe / wpsrecorder.exe not built yet." -ForegroundColor Yellow
    exit 2
}

$OldPlugin = $env:QT_PLUGIN_PATH
$OldFcFile = $env:FONTCONFIG_FILE
$OldFcPath = $env:FONTCONFIG_PATH

try {
    $env:QT_PLUGIN_PATH = "C:\NonExistent_Evil_QtPlugins_Path"
    $env:FONTCONFIG_FILE = "C:\NonExistent_Evil_FontConfig.xml"
    $env:FONTCONFIG_PATH = "C:\NonExistent_Evil_FontConfig_Dir"

    if (Test-Path $CliExe) {
        Write-Host "[GATE-05] Probing $CliExe with poisoned QT_PLUGIN_PATH / FONTCONFIG_* ..." -ForegroundColor Cyan
        & $CliExe --version | Out-Null
        if ($LASTEXITCODE -ne 0) {
            Write-Error "[GATE-05] FAIL: CLI failed under poisoned environment variables (exit=$LASTEXITCODE)."
            exit 1
        }
    }

    if (Test-Path $GuiExe) {
        Write-Host "[GATE-05] Probing $GuiExe --self-test-env with poisoned environment ..." -ForegroundColor Cyan
        $ProbeOut = Join-Path $env:TEMP ("wpsrecorder_gate05_" + [guid]::NewGuid().ToString("N") + ".txt")
        try {
            $Proc = Start-Process -FilePath $GuiExe -ArgumentList "--self-test-env" -Wait -PassThru `
                -NoNewWindow -RedirectStandardOutput $ProbeOut
            $ProbeText = if (Test-Path $ProbeOut) { Get-Content -Path $ProbeOut -Raw } else { "" }
            if ($null -eq $ProbeText) { $ProbeText = "" }
            if ($Proc.ExitCode -ne 0) {
                Write-Error "[GATE-05] FAIL: GUI --self-test-env exit=$($Proc.ExitCode); output=$ProbeText"
                exit 1
            }
            if ($ProbeText -notmatch '"plugin_lock_ok"\s*:\s*true') {
                Write-Error "[GATE-05] FAIL: GUI plugin lock not verified; output=$ProbeText"
                exit 1
            }
            Write-Host "[GATE-05] GUI self-test: $($ProbeText.Trim())" -ForegroundColor DarkGray
        }
        finally {
            Remove-Item -Path $ProbeOut -ErrorAction SilentlyContinue
        }
    }
}
finally {
    $env:QT_PLUGIN_PATH = $OldPlugin
    $env:FONTCONFIG_FILE = $OldFcFile
    $env:FONTCONFIG_PATH = $OldFcPath
}

Write-Host "[GATE-05] PASS: Startup environment variable lock verified." -ForegroundColor Green
exit 0
