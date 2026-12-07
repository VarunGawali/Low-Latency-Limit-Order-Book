# Collect hardware-event profiles of the order book (v0, v1, v2) with Intel VTune.
#
# Must run in an ELEVATED PowerShell (VTune needs administrator rights on
# Windows to read the CPU's performance counters).
#
#   powershell -ExecutionPolicy Bypass -File scripts\vtune_compare.ps1 [-Runs 3] [-Reps 10]
#
# Prerequisite: the three benchmark builds from
#   BUILD_ONLY=1 TMPDIR=<work parent> bash scripts/perf_compare.sh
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
    [string]$VTune = "C:\Program Files (x86)\Intel\oneAPI\vtune\latest\bin64\vtune.exe"
)
$ErrorActionPreference = "Stop"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
           ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw "Run this from an elevated PowerShell (Run as administrator)." }
foreach ($v in "v0", "v1", "v2") {
    if (-not (Test-Path "$Work\$v\lob_bench.exe")) { throw "Missing $Work\$v\lob_bench.exe - build first." }
}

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

for ($r = 1; $r -le $Runs; $r++) {
    foreach ($v in "v0", "v1", "v2") {          # interleaved so drift hits every version
        foreach ($mode in "profile", "gen-only") {
            $tag = "$v-$mode-$r"
            Write-Host "[$r/$Runs] $v $mode"
            $res = Join-Path $out $tag
            & $VTune -collect-with runsa -knob event-config=$events -result-dir $res -quiet `
                -- "$Work\$v\lob_bench.exe" "--$mode" "--reps=$Reps" *>> $log
            if ($LASTEXITCODE -ne 0) { throw "VTune collection failed for $tag (exit $LASTEXITCODE); see $log" }
            & $VTune -report hw-events -result-dir $res -group-by process -format csv `
                -csv-delimiter comma -report-output (Join-Path $out "$tag.csv") *>> $log
            if ($LASTEXITCODE -ne 0) { throw "VTune report failed for $tag (exit $LASTEXITCODE); see $log" }
        }
    }
}
Write-Host "done: results in $out"
