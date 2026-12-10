# Builds vmon-tx.exe, vmon-rx.exe and vmon-latency.exe (Release) into windows\bin.
# Requires Visual Studio 2022 (or Build Tools) with the C++ workload, and CMake 3.20+.
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$build = Join-Path $here "build"
cmake -S $here -B $build -G "Visual Studio 17 2022" -A x64
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
cmake --build $build --config Release --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$bin = Join-Path $here "bin"
New-Item -ItemType Directory -Force $bin | Out-Null
Copy-Item (Join-Path $build "Release\*.exe") $bin -Force
Get-ChildItem $bin -Filter *.exe | Select-Object Name, Length
