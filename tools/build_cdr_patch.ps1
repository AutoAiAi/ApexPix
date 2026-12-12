# Rebuild ONLY libcdr.a from the patched sources (same flags as build_deps.ps1)
# plus the headless cdr_test.exe, into an ASCII temp dir. The release lib in
# third_party/lib is NOT touched until verification passes.
# ASCII-only on purpose (PowerShell 5.1).
$ErrorActionPreference = 'Stop'

function Find-Tool([string]$name) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($base in @('C:\msys64\ucrt64', 'C:\msys64\mingw64')) {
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
$work = Join-Path $env:TEMP 'cdr_patchbuild'
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
foreach ($d in @('cdr\src', 'cdr\inc', 'rv\inc', 'rv\src', 'lcms\include', 'obj', 'lib', 'src')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work $d) | Out-Null
}
Copy-Item (Join-Path $proj 'third_party\libcdr\src\*') (Join-Path $work 'cdr\src') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\libcdr\inc\*') (Join-Path $work 'cdr\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\inc\*') (Join-Path $work 'rv\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\src\*') (Join-Path $work 'rv\src') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lcms2\include\*') (Join-Path $work 'lcms\include') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lib\*.a') (Join-Path $work 'lib') -Force
Copy-Item (Join-Path $proj 'src\*.cpp') (Join-Path $work 'src') -Force
Copy-Item (Join-Path $proj 'src\*.h') (Join-Path $work 'src') -Force
Copy-Item (Join-Path $proj 'tools\cdr_test.cpp') $work -Force

$old = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
$common = @('-std=c++17', '-O2', '-w', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-fno-strict-aliasing')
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
$newLib = Join-Path $work 'lib\libcdr.a'
if (Test-Path $newLib) { Remove-Item $newLib -Force }
& $ar rcs $newLib @objs
if ($LASTEXITCODE -ne 0) { throw 'archive failed' }
Write-Output ("libcdr.a {0:N0} KB" -f ((Get-Item $newLib).Length / 1KB))
$ErrorActionPreference = $old

Push-Location $work
& $gxx @('-std=c++17', '-O2', '-municode', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-w',
         "-I$(Join-Path $work 'src')",
         "-I$(Join-Path $work 'cdr\inc')", "-I$(Join-Path $work 'rv\inc')", "-I$(Join-Path $work 'rv\src')",
         "-I$(Join-Path $work 'lcms\include')",
         'cdr_test.cpp', (Join-Path $work 'src\cdr_renderer.cpp'), '-o', 'cdr_test.exe',
         '-static', '-static-libgcc', '-static-libstdc++',
         $newLib, (Join-Path $work 'lib\librevenge.a'), (Join-Path $work 'lib\liblcms2.a'),
         '-lgdiplus', '-lwindowscodecs', '-lole32', '-loleaut32', '-luuid', '-lshlwapi',
         '-lz', '-lgdi32', '-luser32', '-lm') 2>&1 |
    ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { $_ } }
$code = $LASTEXITCODE
Pop-Location
if ($code -ne 0) { throw "link failed ($code)" }
$exe = Join-Path $work 'cdr_test.exe'
Write-Output ("exe={0:N0} KB path={1}" -f ((Get-Item $exe).Length / 1KB), $exe)
