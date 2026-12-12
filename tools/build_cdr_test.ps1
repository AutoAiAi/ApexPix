# Build the headless CDR self-test (cdr_test.exe) in an ASCII temp dir.
# Script body is ASCII on purpose so it parses under Windows PowerShell 5.1.
$ErrorActionPreference = 'Stop'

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
if (-not $gxx) { throw 'g++ not found (MSYS2 toolchain).' }
$env:PATH = "$(Split-Path -Parent $gxx);C:\msys64\usr\bin;$env:PATH"

$proj = Split-Path -Parent $PSScriptRoot
$work = Join-Path $env:TEMP 'image_viewer_cdrtest'
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
foreach ($d in @('src', 'tp\cdr\inc', 'tp\rv\inc', 'tp\rv\src', 'tp\lcms\include', 'tp\lib')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work $d) | Out-Null
}
Copy-Item (Join-Path $proj 'src\*.cpp') (Join-Path $work 'src') -Force
Copy-Item (Join-Path $proj 'src\*.h') (Join-Path $work 'src') -Force
Copy-Item (Join-Path $proj 'third_party\libcdr\inc\*') (Join-Path $work 'tp\cdr\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\inc\*') (Join-Path $work 'tp\rv\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\src\*') (Join-Path $work 'tp\rv\src') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lcms2\include\*') (Join-Path $work 'tp\lcms\include') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lib\*.a') (Join-Path $work 'tp\lib') -Force

$oldEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
$cmd = @(
    '-std=c++17', '-O2', '-municode', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-w',
    '-I' + (Join-Path $work 'src'),
    '-I' + (Join-Path $work 'tp\cdr\inc'),
    '-I' + (Join-Path $work 'tp\rv\inc'),
    '-I' + (Join-Path $work 'tp\rv\src'),
    '-I' + (Join-Path $work 'tp\lcms\include'),
    (Join-Path $proj 'tools\cdr_test.cpp'),
    (Join-Path $work 'src\cdr_renderer.cpp'),
    '-o', (Join-Path $work 'cdr_test.exe'),
    '-static', '-static-libgcc', '-static-libstdc++',
    (Join-Path $work 'tp\lib\libcdr.a'),
    (Join-Path $work 'tp\lib\librevenge.a'),
    (Join-Path $work 'tp\lib\liblcms2.a'),
    '-lgdiplus', '-lwindowscodecs', '-lole32', '-loleaut32', '-luuid', '-lshlwapi',
    '-lz', '-lgdi32', '-luser32', '-lm'
)
Push-Location $work
& $gxx @cmd 2>&1 | ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { $_ } }
$code = $LASTEXITCODE
Pop-Location
$ErrorActionPreference = $oldEap
if ($code -ne 0) { throw "link failed (exit $code)" }
$exe = Join-Path $work 'cdr_test.exe'
"exe={0:N0} KB  path={1}" -f ((Get-Item $exe).Length / 1KB), $exe
