# build_deps.ps1 - build the static libraries needed for CDR preview (run once, or after upgrading a dep)
#
#   third_party/lcms2      Little-CMS 2: libcdr converts CMYK/LAB -> RGB through it
#   third_party/librevenge libcdr's drawing-model abstraction (MPL 2.0 / LGPL 2.1+)
#   third_party/libcdr     CorelDRAW decoder (MPL 2.0), patched: no boost, no ICU,
#                          CJK farEast font size fix, jsmn-based X6 style JSON
#
# Output: third_party/lib/liblcms2.a, librevenge.a, libcdr.a
# All are linked statically into the app: still a single exe, no runtime DLLs.
#
# NOTE: g++ cannot handle paths containing Chinese characters, so all sources
#       are copied into a pure-ASCII temp dir to compile, then only the .a
#       files are copied back.  Script body is kept ASCII on purpose so it
#       parses under Windows PowerShell 5.1 (which misreads BOM-less UTF-8).
param(
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$tp = $PSScriptRoot
$libDir = Join-Path $tp 'lib'

function Find-Tool([string]$name) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($base in @('C:\msys64\ucrt64', 'C:\msys64\mingw64', 'C:\msys64\clang64',
                        'C:\mingw64', 'C:\MinGW', 'C:\TDM-GCC-64')) {
        $c = Join-Path $base "bin\$name.exe"
        if (Test-Path -LiteralPath $c) { return $c }
    }
    return $null
}

$gxx = Find-Tool 'g++'
$ar  = Find-Tool 'ar'
if (-not $gxx -or -not $ar) { throw 'g++/ar not found. Install MSYS2 toolchain.' }
$env:PATH = "$(Split-Path -Parent $gxx);C:\msys64\usr\bin;$env:PATH"

$lcLib = Join-Path $libDir 'liblcms2.a'
$rvLib = Join-Path $libDir 'librevenge.a'
$cdLib = Join-Path $libDir 'libcdr.a'
if ((Test-Path $lcLib) -and (Test-Path $rvLib) -and (Test-Path $cdLib) -and -not $Force) {
    Write-Host 'Static libs already present; skipping (use -Force to rebuild).'
    exit 0
}

# pure-ASCII compile area
$work = Join-Path $env:TEMP 'image_viewer_deps'
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
foreach ($d in @('lcms2\include', 'lcms2\src', 'libcdr\inc', 'libcdr\src', 'librevenge\inc', 'librevenge\src', 'obj', 'out')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work $d) | Out-Null
}
Copy-Item (Join-Path $tp 'lcms2\include\*') (Join-Path $work 'lcms2\include') -Recurse -Force
Copy-Item (Join-Path $tp 'lcms2\src\*') (Join-Path $work 'lcms2\src') -Recurse -Force
Copy-Item (Join-Path $tp 'libcdr\inc\*') (Join-Path $work 'libcdr\inc') -Recurse -Force
Copy-Item (Join-Path $tp 'libcdr\src\*') (Join-Path $work 'libcdr\src') -Recurse -Force
Copy-Item (Join-Path $tp 'librevenge\inc\*') (Join-Path $work 'librevenge\inc') -Recurse -Force
Copy-Item (Join-Path $tp 'librevenge\src\*') (Join-Path $work 'librevenge\src') -Recurse -Force
New-Item -ItemType Directory -Force -Path $libDir | Out-Null

$common = @('-std=c++17', '-O2', '-w', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-fno-strict-aliasing')

function Build-StaticLib {
    param([string]$name, [string]$srcDir, [string[]]$incs, [string]$outLib, [string]$ext = '.cpp')
    $objs = @()
    foreach ($f in (Get-ChildItem $srcDir -Filter "*$ext")) {
        $obj = Join-Path $work ("obj\{0}_{1}.o" -f $name, $f.BaseName)
        $objs += $obj
        $cmd = $common + $incs + @('-c', $f.FullName, '-o', $obj)
        & $gxx @cmd
        if ($LASTEXITCODE -ne 0) { throw "Compile failed: $($f.Name)" }
    }
    $tmpLib = Join-Path $work "out\$name.a"
    if (Test-Path $tmpLib) { Remove-Item $tmpLib -Force }
    & $ar rcs $tmpLib @objs
    if ($LASTEXITCODE -ne 0) { throw "Archive failed: $name" }
    Copy-Item $tmpLib $outLib -Force
    Write-Host ("  {0}  {1:N1} KB" -f (Split-Path $outLib -Leaf), ((Get-Item $outLib).Length / 1KB))
}

Write-Host 'Building lcms2 (C, vendored)...'
$gcc = Find-Tool 'gcc'
if (-not $gcc) { throw 'gcc not found (needed for lcms2 C sources).' }
$lcCommon = @('-O2', '-w', '-DNOMINMAX')
$objs = @()
foreach ($f in (Get-ChildItem (Join-Path $work 'lcms2\src') -Filter '*.c')) {
    $obj = Join-Path $work ("obj\lcms2_{0}.o" -f $f.BaseName)
    $objs += $obj
    $cmd = $lcCommon + @("-I$(Join-Path $work 'lcms2\include')", '-c', $f.FullName, '-o', $obj)
    & $gcc @cmd
    if ($LASTEXITCODE -ne 0) { throw "Compile failed: $($f.Name)" }
}
$tmpLib = Join-Path $work 'out\liblcms2.a'
if (Test-Path $tmpLib) { Remove-Item $tmpLib -Force }
& $ar rcs $tmpLib @objs
if ($LASTEXITCODE -ne 0) { throw 'Archive failed: lcms2' }
Copy-Item $tmpLib $lcLib -Force
Write-Host ("  liblcms2.a  {0:N1} KB" -f ((Get-Item $lcLib).Length / 1KB))

Write-Host 'Building librevenge...'
Build-StaticLib -name 'librevenge' -srcDir (Join-Path $work 'librevenge\src') `
    -incs @("-I$(Join-Path $work 'librevenge\inc')", "-I$(Join-Path $work 'librevenge\src')") `
    -outLib $rvLib

Write-Host 'Building libcdr...'
Build-StaticLib -name 'libcdr' -srcDir (Join-Path $work 'libcdr\src') `
    -incs @("-I$(Join-Path $work 'libcdr\src')", "-I$(Join-Path $work 'libcdr\inc')",
            "-I$(Join-Path $work 'librevenge\inc')", "-I$(Join-Path $work 'lcms2\include')") `
    -outLib $cdLib

Write-Host 'Done.'
