# Build a DEBUG-instrumented libcdr (log every CDR record) plus the cdr_dump
# probe, in an ASCII temp dir. Used only for diagnosing uninstrumented records
# (e.g. bitmaps that libcdr currently skips). ASCII-only on purpose.
$ErrorActionPreference = 'Stop'

function Find-Tool([string]$name) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($base in @('C:\msys64\ucrt64', 'C:\msys64\mingw64', 'C:\msys64\clang64')) {
        $c = Join-Path $base "bin\$name.exe"
        if (Test-Path -LiteralPath $c) { return $c }
    }
    return $null
}

$gxx = Find-Tool 'g++'
$ar = Find-Tool 'ar'
if (-not $gxx -or -not $ar) { throw 'toolchain not found' }
$env:PATH = "$(Split-Path -Parent $gxx);C:\msys64\usr\bin;$env:PATH"

$proj = Split-Path -Parent $PSScriptRoot
$work = Join-Path $env:TEMP 'cdr_dbgbuild'
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
foreach ($d in @('cdr\src', 'cdr\inc', 'rv\inc', 'rv\src', 'lcms\include', 'obj', 'lib')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work $d) | Out-Null
}
Copy-Item (Join-Path $proj 'third_party\libcdr\src\*') (Join-Path $work 'cdr\src') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\libcdr\inc\*') (Join-Path $work 'cdr\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\inc\*') (Join-Path $work 'rv\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\src\*') (Join-Path $work 'rv\src') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lcms2\include\*') (Join-Path $work 'lcms\include') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lib\*.a') (Join-Path $work 'lib') -Force
Copy-Item (Join-Path $proj 'tools\cdr_dump.cpp') $work -Force

$old = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
$common = @('-std=c++17', '-O1', '-w', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-DDEBUG',
            '-fno-strict-aliasing')
$incs = @("-I$(Join-Path $work 'cdr\src')", "-I$(Join-Path $work 'cdr\inc')",
          "-I$(Join-Path $work 'rv\inc')", "-I$(Join-Path $work 'rv\src')",
          "-I$(Join-Path $work 'lcms\include')")

$objs = @()
foreach ($f in (Get-ChildItem (Join-Path $work 'cdr\src') -Filter '*.cpp')) {
    $obj = Join-Path $work ("obj\cdr_{0}.o" -f $f.BaseName)
    $objs += $obj
    & $gxx @($common + $incs + @('-c', $f.FullName, '-o', $obj)) 2>&1 |
        ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { $_ } }
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $($f.Name)" }
}
$dbgLib = Join-Path $work 'lib\libcdr_dbg.a'
if (Test-Path $dbgLib) { Remove-Item $dbgLib -Force }
& $ar rcs $dbgLib @objs
Write-Output "libcdr_dbg.a $((Get-Item $dbgLib).Length) bytes"

Push-Location $work
& $gxx @('-std=c++17', '-O1', '-municode', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-w',
         "-I$(Join-Path $work 'cdr\inc')", "-I$(Join-Path $work 'rv\inc')", "-I$(Join-Path $work 'rv\src')",
         'cdr_dump.cpp', '-o', 'cdr_dump_dbg.exe',
         '-static', '-static-libgcc', '-static-libstdc++',
         $dbgLib, (Join-Path $work 'lib\librevenge.a'), (Join-Path $work 'lib\liblcms2.a'),
         '-lz', '-lgdi32', '-luser32', '-lm') 2>&1 |
    ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { $_ } }
$code = $LASTEXITCODE
Pop-Location
$ErrorActionPreference = $old
if ($code -ne 0) { throw "link failed ($code)" }
$exe = Join-Path $work 'cdr_dump_dbg.exe'
"exe={0} bytes path={1}" -f (Get-Item $exe).Length, $exe
