$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")

Push-Location $RepoRoot
try {
    $InGit = git rev-parse --is-inside-work-tree 2>$null
    if ($LASTEXITCODE -eq 0 -and $InGit -eq "true") {
        $Tracked = git ls-files
        $ForbiddenPatterns = @(
            "^src/third_party/",
            "^src/bin/",
            "^build",
            "\.dmp$",
            "\.mp4$",
            "\.mov$",
            "\.avi$",
            "\.flv$"
        )
        $BadFiles = @()
        foreach ($File in $Tracked) {
            foreach ($Pat in $ForbiddenPatterns) {
                if ($File -match $Pat) {
                    $BadFiles += $File
                    break
                }
            }
        }
        if ($BadFiles.Count -gt 0) {
            Write-Error "[GATE-06] FAIL: Forbidden artifacts tracked in Git:`n$($BadFiles -join "`n")"
            exit 1
        }
    }

    $ClangFormat = Get-Command "clang-format" -ErrorAction SilentlyContinue
    if ($ClangFormat) {
        $CppFiles = Get-ChildItem -Path "src", "tests" -Include *.h,*.hpp,*.cpp -Recurse -ErrorAction SilentlyContinue
        foreach ($F in $CppFiles) {
            & $ClangFormat.Source --dry-run --Werror $F.FullName 2>$null
            if ($LASTEXITCODE -ne 0) {
                Write-Error "[GATE-06] FAIL: Formatting violation in $($F.FullName)"
                exit 1
            }
        }
    }
}
finally {
    Pop-Location
}

Write-Host "[GATE-06] PASS: Repository hygiene & static checks passed." -ForegroundColor Green
exit 0
