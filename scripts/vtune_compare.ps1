# Collect hardware-event profiles of every built order-book version (v0, v1, ...)
# with Intel VTune.
#
# Must run in an ELEVATED PowerShell (VTune needs administrator rights on
# Windows to read the CPU's performance counters).
#
#   powershell -ExecutionPolicy Bypass -File scripts\vtune_compare.ps1 [-Runs 3] [-Reps 10] [-Versions v2,v3]
#
# Prerequisite: the benchmark builds from
#   BUILD_ONLY=1 TMPDIR=<work parent> bash scripts/perf_compare.sh
#
# Set LOB_NO_LARGE_PAGES=1 before running to profile v3+ without large pages.
#
# For each run, version and mode it profiles:
#   lob_bench --profile   generation + book construction + all order operations
#   lob_bench --gen-only  the same without the order operations
# and exports per-process event counts. tools/vtune_summary.py subtracts
# gen-only from profile and normalizes per operation.
param(
    [int]$Runs = 3,
    [int]$Reps = 10,
    [string]$Work = "$env:LOCALAPPDATA\Temp\lobperf\lob-perf-compare",
    [string]$VTune = "C:\Program Files (x86)\Intel\oneAPI\vtune\latest\bin64\vtune.exe",
    [string[]]$Versions = @()   # default: every v* directory with a lob_bench.exe
)
$ErrorActionPreference = "Stop"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw "Run this from an elevated PowerShell (Run as administrator)." }
# "powershell -File" passes "-Versions v3,v4" as one string: split it.
$Versions = @($Versions | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
if ($Versions.Count -eq 0) {
    $Versions = @(Get-ChildItem $Work -Directory | Where-Object { $_.Name -match '^v\d+$' -and
                  (Test-Path (Join-Path $_.FullName "lob_bench.exe")) } | Sort-Object Name | ForEach-Object Name)
}
if ($Versions.Count -eq 0) { throw "No builds found under $Work - build first." }
foreach ($v in $Versions) {
    if (-not (Test-Path "$Work\$v\lob_bench.exe")) { throw "Missing $Work\$v\lob_bench.exe - build first." }
}
Write-Host "profiling versions: $($Versions -join ', ')"

# Sample-after values are chosen so every event gets thousands of samples.
$events = @(
    "CPU_CLK_UNHALTED.THREAD:sa=2000003",
    "INST_RETIRED.ANY:sa=2000003",
    "MEM_INST_RETIRED.ALL_LOADS:sa=200003",
    "MEM_LOAD_RETIRED.L1_MISS:sa=20011",
    "MEM_LOAD_RETIRED.L2_MISS:sa=5003",
    "MEM_LOAD_RETIRED.L3_MISS:sa=1009",
    "DTLB_LOAD_MISSES.WALK_COMPLETED:sa=1009",
    "BR_MISP_RETIRED.ALL_BRANCHES:sa=20011"
) -join ","

# The benchmarks need MinGW's runtime DLLs.
$env:PATH = "C:\msys64\mingw64\bin;" + $env:PATH

$out = Join-Path $Work "vtune"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory $out | Out-Null
$log = Join-Path $out "collect.log"

# VTune writes progress to stderr. Under "Stop", Windows PowerShell 5.1 turns
# any redirected native stderr line into a terminating error, so from here on
# failures are detected through $LASTEXITCODE instead.
$ErrorActionPreference = "Continue"

# One line per profile in a plain UTF-8 file, so the outcome of every step
# survives even if this window closes. A failed profile is retried once, then
# skipped; tools/vtune_summary.py ignores incomplete profile/gen-only pairs.
$status = Join-Path $out "status.txt"
function Write-Status([string]$line) {
    Add-Content -Path $status -Value ("{0:HH:mm:ss} {1}" -f (Get-Date), $line) -Encoding utf8
    Write-Host $line
}

function Invoke-Profile([string]$v, [string]$mode, [string]$tag) {
    $res = Join-Path $out $tag
    if (Test-Path $res) { Remove-Item -Recurse -Force $res }
    & $VTune -collect-with runsa -knob event-config=$events -result-dir $res -quiet `
        -- "$Work\$v\lob_bench.exe" "--$mode" "--reps=$Reps" *>> $log
    if ($LASTEXITCODE -ne 0) { return "collect exit $LASTEXITCODE" }
    & $VTune -report hw-events -result-dir $res -group-by process -format csv `
        -csv-delimiter comma -report-output (Join-Path $out "$tag.csv") *>> $log
    if ($LASTEXITCODE -ne 0) { return "report exit $LASTEXITCODE" }
    return ""
}

try {
    Write-Status "start: versions $($Versions -join ',') runs $Runs reps $Reps large-pages-disabled=$($env:LOB_NO_LARGE_PAGES)"
    for ($r = 1; $r -le $Runs; $r++) {
        foreach ($v in $Versions) {                 # interleaved so drift hits every version
            foreach ($mode in "profile", "gen-only") {
                $tag = "$v-$mode-$r"
                $err = Invoke-Profile $v $mode $tag
                if ($err) {
                    Write-Status "RETRY $tag ($err)"
                    $err = Invoke-Profile $v $mode $tag
                }
                if ($err) { Write-Status "FAIL $tag ($err)" } else { Write-Status "ok   $tag" }
            }
        }
    }
    Write-Status "done: results in $out"
} catch {
    Write-Status "ABORT: $($_.Exception.Message)"
    exit 1
}
