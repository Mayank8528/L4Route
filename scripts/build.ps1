param(
    [ValidateSet("Debug", "Release")]
    [string]$Config = "Release"
)

$ErrorActionPreference = "Stop"

# Ensure WinLibs GCC/Ninja and pip-installed CMake are on PATH if not already present
if (-not (Get-Command g++ -ErrorAction SilentlyContinue) -or ((g++ --version | Select-Object -First 1) -match "6\.3\.0")) {
    $winlibsBin = (Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\BrechtSanders.WinLibs*\mingw64\bin" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1).FullName
    if ($winlibsBin) {
        $env:PATH = "$winlibsBin;$env:PATH"
    }
}

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    $pipCmake = Get-ChildItem "$env:LOCALAPPDATA\Packages\PythonSoftwareFoundation.Python*\LocalCache\local-packages\Python*\Scripts" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($pipCmake) {
        $env:PATH = "$($pipCmake.FullName);$env:PATH"
    }
}

$gxx = (Get-Command g++).Source
$gcc = (Get-Command gcc).Source

if (-not (Test-Path "build\CMakeCache.txt")) {
    cmake -B build -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DCMAKE_CXX_COMPILER=$gxx"
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}

cmake --build build -j
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
