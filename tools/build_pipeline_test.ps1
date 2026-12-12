# build_pipeline_test.ps1 —— 编译「解码分发链路」的无界面验证程序 fmt_view
#
# 走的是和主程序完全相同的 DecodeAnyFile 分发路径（只是把窗口换成打印+存 PNG），
# 用来验证 .cdr 之类新格式在正式代码里的接入情况。
$ErrorActionPreference = 'Stop'
$env:PATH = "C:\msys64\mingw64\bin;C:\msys64\usr\bin;$env:PATH"
Set-Location 'C:\'

$proj = Split-Path -Parent $PSScriptRoot
$work = Join-Path $env:TEMP 'image_viewer_fmt'
if (Test-Path -LiteralPath $work) {
    try { Remove-Item -LiteralPath $work -Recurse -Force } catch {}
}
foreach ($d in @('src', 'tp\cdr\inc', 'tp\rv\inc', 'tp\lib')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work $d) | Out-Null
}
Copy-Item (Join-Path $proj 'src\*.cpp') (Join-Path $work 'src') -Force
Copy-Item (Join-Path $proj 'src\*.h') (Join-Path $work 'src') -Force
Copy-Item (Join-Path $proj 'third_party\libcdr\inc\*') (Join-Path $work 'tp\cdr\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\librevenge\inc\*') (Join-Path $work 'tp\rv\inc') -Recurse -Force
Copy-Item (Join-Path $proj 'third_party\lib\*.a') (Join-Path $work 'tp\lib') -Force

$src = @(
    'qoi_decoder.cpp', 'anim_decoder.cpp', 'exif_reader.cpp', 'image_ops.cpp', 'svg_renderer.cpp',
    'psd_decoder.cpp', 'embedded_preview.cpp', 'exr_decoder.cpp', 'dxf_renderer.cpp',
    'pdf_renderer.cpp', 'ps_renderer.cpp', 'image_doc.cpp', 'cdr_renderer.cpp', 'cdr_preview.cpp',
    'cdr_com.cpp', 'cdr_svg.cpp', 'icu_shim.cpp', 'cmyk_profile.cpp'
)
$cmd = @(
    '-std=c++17', '-O2', '-w', '-municode',
    '-DUNICODE', '-D_UNICODE', '-DNOMINMAX',
    '-I' + (Join-Path $work 'src'),
    '-I' + (Join-Path $work 'tp\cdr\inc'),
    '-I' + (Join-Path $work 'tp\rv\inc'),
    (Join-Path $proj 'tools\fmt_view.cpp')
)
foreach ($s in $src) { $cmd += (Join-Path $work "src\$s") }
$cmd += @(
    '-o', (Join-Path $work 'fmt_view.exe'),
    '-static', '-static-libgcc', '-static-libstdc++',
    '-lgdiplus', '-lwindowscodecs', '-lole32', '-loleaut32', '-luuid',
    '-lshlwapi', '-lshell32', '-lz', '-lgdi32', '-luser32',
    (Join-Path $work 'tp\lib\libcdr.a'),
    (Join-Path $work 'tp\lib\librevenge.a'),
    'C:\msys64\mingw64\lib\liblcms2.a'
)
& 'C:\msys64\mingw64\bin\g++.exe' @cmd
if ($LASTEXITCODE -ne 0) { throw '链接失败' }
"fmt_view: {0:N0} KB" -f ((Get-Item (Join-Path $work 'fmt_view.exe')).Length / 1KB)
