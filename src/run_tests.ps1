# This file will be placed in the install directory and can be run from there.

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
Set-Location $scriptDir

# ---- the native build (no Cygwin or MSYS runtime in bin) ---------------------
# The tests are run from test\: they write their temporary files beside
# themselves, and the install gives the user who installed write access there.
if (-not ((Test-Path "bin\cygwin1.dll") -or (Test-Path "bin\msys-2.0.dll"))) {
    $rampart = Join-Path $scriptDir "bin\rampart.exe"
    $testDir = Join-Path $scriptDir "test"
    Set-Location $testDir
    try {
        [IO.File]::WriteAllText((Join-Path $testDir ".rp-write-test"), "")
        Remove-Item (Join-Path $testDir ".rp-write-test")
    } catch {
        Write-Host "Cannot write in '$testDir', which the tests need to."
        Write-Host "Run this as the user who installed rampart, or from an elevated prompt."
        exit 1
    }

    # Some tests use bash, cat, sleep and the like, and rampart.utils.shell()
    # runs $SHELL when it is set (cmd.exe otherwise).  Git for Windows has them;
    # without it those tests skip themselves.
    $gitBin = $null
    $cands = @()
    $git = Get-Command git.exe -ErrorAction SilentlyContinue
    if ($git) { $cands += (Join-Path (Split-Path -Parent (Split-Path -Parent $git.Source)) "usr\bin") }
    foreach ($base in @($env:ProgramW6432, $env:ProgramFiles, (Join-Path $env:LOCALAPPDATA "Programs"))) {
        if ($base) { $cands += (Join-Path $base "Git\usr\bin") }
    }
    foreach ($c in $cands) {
        if (Test-Path (Join-Path $c "bash.exe")) { $gitBin = $c; break }
    }
    if ($gitBin) {
        # in front: Windows has a timeout.exe and a find.exe of its own
        $env:PATH = "$gitBin;$env:PATH"
        if (-not $env:SHELL) { $env:SHELL = (Join-Path $gitBin "bash.exe") }
    } else {
        Write-Host "Git for Windows was not found: the tests that need its bash, cat and sleep are skipped."
    }

    # Run one test, showing its output as it is written -- a partial line too,
    # as when a test prints its name and then the result -- and collecting its
    # lines.  Piping the program into PowerShell would hold back each line
    # until its newline.  cmd joins stderr to stdout, in the order written.
    function Invoke-Test([string]$exe, [string]$file, $lines) {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $env:ComSpec
        $psi.Arguments = '/d /s /c ""' + $exe + '" "' + $file + '" 2>&1"'
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.WorkingDirectory = (Get-Location).Path
        $p = [System.Diagnostics.Process]::Start($psi)
        $in = $p.StandardOutput.BaseStream
        $dec = [System.Text.Encoding]::UTF8.GetDecoder()
        $buf = New-Object byte[] 8192
        $chars = New-Object char[] 8200
        $pending = New-Object System.Text.StringBuilder
        while (($n = $in.Read($buf, 0, $buf.Length)) -gt 0) {
            $s = [string]::new($chars, 0, $dec.GetChars($buf, 0, $n, $chars, 0))
            [Console]::Out.Write($s)
            [Console]::Out.Flush()
            [void]$pending.Append($s)
            $t = $pending.ToString()
            $i = $t.LastIndexOf("`n")
            if ($i -ge 0) {
                foreach ($l in $t.Substring(0, $i).Split("`n")) { $lines.Add($l.TrimEnd("`r")) }
                [void]$pending.Clear()
                [void]$pending.Append($t.Substring($i + 1))
            }
        }
        if ($pending.Length -gt 0) { $lines.Add($pending.ToString().TrimEnd("`r")) }
        $p.WaitForExit()
        return $p.ExitCode
    }

    # rampart writes UTF-8 (and switches the console to it while it runs)
    $prevEncoding = [Console]::OutputEncoding
    [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding $false

    $failed = 0
    $passed = 0
    $failLines = 0
    $summary = @()
    $tests = @(Get-ChildItem -Path (Join-Path $testDir "*-test.js") | Sort-Object Name)
    # rampart-url.js has its own tests; it is only in a full (build) install
    $urlTest = Join-Path $scriptDir "modules\rampart-url.js"
    if (Test-Path $urlTest) { $tests += Get-Item $urlTest }
    $ErrorActionPreference = "Continue"    # a line on stderr is not an error of this script
    foreach ($test in $tests) {
        Write-Host ""
        Write-Host $test.Name
        $out = New-Object System.Collections.Generic.List[string]
        $code = Invoke-Test $rampart $test.FullName $out
        # a test can report failures and still exit 0
        $bad = @($out | Where-Object { $_ -match '>>>>> FAILED <<<<<' })
        if ($code -ne 0 -or $bad.Count -gt 0) {
            $failed++
            if ($bad.Count -gt 0) {
                $failLines += $bad.Count
                foreach ($b in $bad) { $summary += "  $($test.Name): " + ($b -replace '\s*-\s*>>>>> FAILED <<<<<.*$', '') }
            } else {
                $failLines++
                $summary += "  $($test.Name): exit code $code"
            }
        } else {
            $passed++
        }
    }
    Remove-Item -Recurse -Force (Join-Path $testDir "tmp-test") -ErrorAction SilentlyContinue
    [Console]::OutputEncoding = $prevEncoding

    Write-Host ""
    if ($failed -gt 0) {
        Write-Host "$passed passed, $failed failed ($failLines individual test failures)." -ForegroundColor Red
        Write-Host ""
        Write-Host "Failed tests:"
        $summary | ForEach-Object { Write-Host $_ }
        exit 1
    }
    Write-Host "All $passed tests passed." -ForegroundColor Green
    exit 0
}

# Check for dev/shm directory (required by Cygwin runtime)
$devShm = Join-Path (Split-Path -Parent $scriptDir) "dev\shm"
if (-not (Test-Path $devShm)) {
    Write-Host "The directory '$devShm' is required by the Cygwin runtime but does not exist."
    $resp = Read-Host "Create it? (Y/n)"
    if ($resp -eq '' -or $resp -match '^[Yy]') {
        New-Item -ItemType Directory -Path $devShm -Force | Out-Null
        Write-Host "Created '$devShm'"
    } else {
        Write-Host "Cannot run tests without '$devShm'. Exiting."
        exit 1
    }
}

$failed = 0
$passed = 0
$testFiles = Get-ChildItem -Path "test\*-test.js" | Sort-Object Name

foreach ($test in $testFiles) {
    Write-Host ""
    Write-Host $test.Name
    & "bin\rampart.exe" $test.FullName
    if ($LASTEXITCODE -ne 0) {
        Write-Host "Test $($test.Name) failed" -ForegroundColor Red
        $failed++
    } else {
        $passed++
    }
}

# also run the rampart-url.js, which has its own tests
Write-Host ""
Write-Host "modules\rampart-url.js"
& "bin\rampart.exe" "modules\rampart-url.js"
if ($LASTEXITCODE -ne 0) {
    Write-Host "Test rampart-url.js failed" -ForegroundColor Red
    $failed++
} else {
    $passed++
}

Write-Host ""
if ($failed -gt 0) {
    Write-Host "$passed passed, $failed failed." -ForegroundColor Red
    exit 1
} else {
    Write-Host "All $passed tests passed." -ForegroundColor Green
}
