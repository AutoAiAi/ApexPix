# dbg_crash.ps1 —— 编译带调试信息的 cdr_test 并跑一次，定位崩溃偏移
$ErrorActionPreference = 'Stop'
$env:PATH = "C:\msys64\mingw64\bin;C:\msys64\usr\bin;$env:PATH"
Set-Location 'C:\'

$w = Join-Path $env:TEMP 'image_viewer_cdrtest'
$proj = 'F:\万能图片查看器'
$gxx = 'C:\msys64\mingw64\bin\g++.exe'

$cmd = @(
    '-std=c++17', '-O0', '-g', '-municode', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX', '-w',
    '-I' + (Join-Path $w 'src'),
    '-I' + (Join-Path $w 'tp\cdr\inc'),
    '-I' + (Join-Path $w 'tp\rv\inc'),
    (Join-Path $proj 'tools\cdr_test.cpp'),
    (Join-Path $proj 'src\cdr_renderer.cpp'),
    (Join-Path $w 'src\icu_shim.cpp'),
    '-o', (Join-Path $w 'cdr_dbg.exe'),
    '-static', '-static-libgcc', '-static-libstdc++',
    (Join-Path $w 'tp\lib\libcdr.a'),
    (Join-Path $w 'tp\lib\librevenge.a'),
    'C:\msys64\mingw64\lib\liblcms2.a',
    '-lgdiplus', '-lwindowscodecs', '-lole32', '-loleaut32', '-luuid', '-lshlwapi',
    '-lz', '-lgdi32', '-luser32', '-lm'
)
& $gxx @cmd
if ($LASTEXITCODE -ne 0) { throw 'build failed' }

$exe = Join-Path $w 'cdr_dbg.exe'
& $exe (Join-Path $env:TEMP 'cdrsamples\zip1.cdr') (Join-Path $env:TEMP 'cdrshots\zip1.png') 1400
