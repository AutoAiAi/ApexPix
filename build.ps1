param(
    [switch]$Run
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

function Find-Tool([string]$name) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $candidates = @(
        "C:\msys64\mingw64\bin\$name.exe",
        "C:\msys64\ucrt64\bin\$name.exe",
        "C:\msys64\clang64\bin\$name.exe",
        "C:\mingw64\bin\$name.exe",
        "C:\MinGW\bin\$name.exe",
        "C:\TDM-GCC-64\bin\$name.exe",
        "C:\Program Files\LLVM\bin\$name.exe"
    )
    foreach ($c in $candidates) { if (Test-Path -LiteralPath $c) { return $c } }
    return $null
}

$gxx = Find-Tool 'g++'
if (-not $gxx) { throw '未找到 g++（MinGW-w64）。请安装 MSYS2 并把 mingw64\bin 加入 PATH。' }
$windres = Find-Tool 'windres'

# 让 windres 的预处理子进程能找到 gcc 及其运行库
$toolDir = Split-Path -Parent $gxx
$msysRoot = Split-Path -Parent $toolDir
$env:PATH = "$toolDir;$msysRoot\usr\bin;$env:PATH"

$binDir = Join-Path $root 'bin'
New-Item -ItemType Directory -Force -Path $binDir | Out-Null

# windres / gcc 对含中文的路径支持不好，统一放到纯 ASCII 的临时工作区编译
$work = Join-Path $env:TEMP 'image_viewer_build'
if (Test-Path -LiteralPath $work) { Remove-Item -LiteralPath $work -Recurse -Force }
New-Item -ItemType Directory -Force -Path $work | Out-Null
Copy-Item -Path (Join-Path $root 'src\*') -Destination $work -Recurse -Force

# 第三方源码（CorelDRAW 解码 libcdr / librevenge）也复制进 ASCII 工作区：
# g++ 无法处理含中文的 -I 路径，静态库也一并拷过来按文件名链接。
$tpDir = Join-Path $root 'third_party'
$haveCdr = Test-Path -LiteralPath (Join-Path $tpDir 'lib\libcdr.a')
if ($haveCdr) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work 'tp\cdr\inc'),
        (Join-Path $work 'tp\rv\inc'), (Join-Path $work 'tp\lcms\include'),
        (Join-Path $work 'tp\lib') | Out-Null
    Copy-Item -Path (Join-Path $tpDir 'libcdr\inc\*') -Destination (Join-Path $work 'tp\cdr\inc') -Recurse -Force
    Copy-Item -Path (Join-Path $tpDir 'librevenge\inc\*') -Destination (Join-Path $work 'tp\rv\inc') -Recurse -Force
    Copy-Item -Path (Join-Path $tpDir 'lcms2\include\*') -Destination (Join-Path $work 'tp\lcms\include') -Recurse -Force
    Copy-Item -Path (Join-Path $tpDir 'lib\*.a') -Destination (Join-Path $work 'tp\lib') -Force
} else {
    Write-Warning '未找到 third_party\lib\libcdr.a，先跑一次 third_party\build_deps.ps1（CDR 预览将被跳过）'
}

# HEIC/HEIF 解码（libheif + libde265 静态库）也拷进工作区
$heifSrc = Join-Path $tpDir 'heif'
if (Test-Path -LiteralPath (Join-Path $heifSrc 'lib\libheif.a')) {
    New-Item -ItemType Directory -Force -Path (Join-Path $work 'tp\heif\lib'),
        (Join-Path $work 'tp\heif\include') | Out-Null
    Copy-Item -Path (Join-Path $heifSrc 'lib\*.a') -Destination (Join-Path $work 'tp\heif\lib') -Force
    Copy-Item -Path (Join-Path $heifSrc 'include\*') -Destination (Join-Path $work 'tp\heif\include') -Recurse -Force
} else {
    Write-Warning '未找到 third_party\heif\lib\libheif.a，HEIC 解码将被跳过'
}

Push-Location $work
try {
    $res = 'app_res.o'
    if ($windres -and (Test-Path -LiteralPath 'app.rc')) {
        $shimDir = Join-Path $env:TEMP 'ucrt_shim'
        if (Test-Path -LiteralPath (Join-Path $shimDir 'cc1.exe')) {
            # windres 自己调 gcc 预处理会因缺 UCRT 转发 DLL 静默失败；
            # 指定 g++ 作预处理器并 -x c（走 cc1）+ -B 补齐目录
            & $windres "--preprocessor=$gxx" '--preprocessor-arg=-E' '--preprocessor-arg=-x' `
                '--preprocessor-arg=c' "--preprocessor-arg=-B$shimDir\" 'app.rc' '-O' 'coff' '-o' $res
        } else {
            & $windres 'app.rc' -O coff -o $res
        }
        if ($LASTEXITCODE -ne 0) { throw 'windres 编译资源失败' }
    } else {
        $res = $null
        Write-Warning '未找到 windres，跳过图标与清单资源'
    }

    $cxxFlags = @(
        '-std=c++17', '-O2', '-Wall',
        '-municode', '-mwindows',
        '-DUNICODE', '-D_UNICODE', '-DNOMINMAX',
        '-I', '.'
    )
    # 本机若缺 UCRT 的 api-ms-win-crt-*.dll（cc1plus/cc1 会静默起不来），
    # 用一个补齐了运行库的目录承接编译器组件；存在就挂上去。
    $shim = Join-Path $env:TEMP 'ucrt_shim'
    if (Test-Path -LiteralPath (Join-Path $shim 'cc1plus.exe')) {
        Write-Host "使用编译器运行库补齐目录: $shim"
        $cxxFlags += @('-B', "$shim\")
    }
    if ($haveCdr) {
        $cxxFlags += @('-I', 'tp\cdr\inc', '-I', 'tp\rv\inc', '-I', 'tp\lcms\include')
    }
    $haveHeif = Test-Path -LiteralPath (Join-Path $work 'tp\heif\lib\libheif.a')
    if ($haveHeif) { $cxxFlags += @('-I', 'tp\heif\include', '-DLIBHEIF_STATIC_BUILD') }

    $libs = @(
        '-static', '-static-libgcc', '-static-libstdc++',
        '-lgdiplus', '-lwindowscodecs', '-lwinhttp', '-lole32', '-loleaut32', '-luuid',
        '-ldwmapi', '-lshlwapi', '-lcomdlg32', '-lshell32', '-lcomctl32', '-lwinspool',
        '-luxtheme', '-lz',
        '-lgdi32', '-luser32', '-ladvapi32'
    )

    $sources = @('main.cpp', 'app_core.cpp', 'app_paint.cpp', 'image_doc.cpp', 'qoi_decoder.cpp',
                 'i18n.cpp',
                 'anim_decoder.cpp', 'exif_reader.cpp', 'image_ops.cpp', 'svg_renderer.cpp',
                 'psd_decoder.cpp', 'embedded_preview.cpp', 'exr_decoder.cpp', 'dxf_renderer.cpp',
                 'pdf_renderer.cpp', 'ps_renderer.cpp', 'cmyk_profile.cpp', 'updater.cpp', 'aiphoto_dl.cpp',
                 'wallmotion_dl.cpp',
                 'dwg_plugin.cpp', 'dwg_dl.cpp',
                 'heic_decoder.cpp')
    if ($haveCdr) { $sources += @('cdr_renderer.cpp', 'cdr_preview.cpp', 'cdr_com.cpp', 'cdr_svg.cpp') }
    $args = @()
    $args += $cxxFlags
    $args += $sources
    if ($res) { $args += $res }
    $args += @('-o', 'viewer.exe')
    $args += $libs
    if ($haveCdr) {
        # 静态库放最后，且用相对文件名（PowerShell 会把 -lcdr-0.1 拆坏）
        $args += @('tp\lib\libcdr.a', 'tp\lib\librevenge.a', 'tp\lib\liblcms2.a')
    }
    if ($haveHeif) {
        $args += @('tp\heif\lib\libheif.a', 'tp\heif\lib\libde265.a')
    }

    Write-Host "编译中... $gxx"
    # g++ writes normal warnings to stderr; PowerShell 5.1 wraps native
    # stderr as ErrorRecords.  With ErrorActionPreference=Stop that would
    # abort on a mere warning, so temporarily relax it and judge by exit code.
    $oldEap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    & $gxx @args 2>&1 | ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { $_ } }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $oldEap
    if ($code -ne 0) { throw "编译失败 (exit $code)" }

    $out = Join-Path $binDir 'ApexPix.exe'
    Copy-Item -LiteralPath (Join-Path $work 'viewer.exe') -Destination $out -Force

    # 资源管理器缩略图提供程序（COM in-proc server），壳子而已，不含解码器
    $dllFlags = @('-std=c++17', '-O2', '-Wall', '-shared', '-DUNICODE', '-D_UNICODE', '-DNOMINMAX')
    if (Test-Path -LiteralPath (Join-Path $shim 'cc1plus.exe')) { $dllFlags += @('-B', "$shim\") }
    $dllLibs = @('-static', '-static-libgcc', '-static-libstdc++', '-lgdiplus', '-lole32',
                 '-luuid', '-lshell32', '-loleaut32', '-lgdi32', '-luser32', '-ladvapi32')
    Write-Host '编译缩略图提供程序...'
    $ErrorActionPreference = 'Continue'
    & $gxx @dllFlags 'thumbprov.cpp' '-o' 'thumbprov.dll' @dllLibs 2>&1 |
        ForEach-Object { if ($_ -is [System.Management.Automation.ErrorRecord]) { $_.ToString() } else { $_ } }
    $code2 = $LASTEXITCODE
    $ErrorActionPreference = $oldEap
    if ($code2 -ne 0) { throw "缩略图提供程序编译失败 (exit $code2)" }
    # 资源管理器会把这个 DLL 载入进程，编译完可能拷不进去——杀掉缩略图宿主/重启资源管理器再试
    $dllOut = Join-Path $binDir 'thumbprov.dll'
    $copied = $false
    for ($i = 0; $i -lt 3 -and -not $copied; $i++) {
        try {
            Copy-Item -LiteralPath (Join-Path $work 'thumbprov.dll') -Destination $dllOut -Force -ErrorAction Stop
            $copied = $true
        } catch {
            Get-Process dllhost -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
            Start-Sleep -Milliseconds 600
            if ($i -ge 1) {
                $hasExp = Get-Process explorer -ErrorAction SilentlyContinue
                if ($hasExp) {
                    Stop-Process -Name explorer -Force -ErrorAction SilentlyContinue
                    Start-Sleep -Milliseconds 900
                    Start-Process explorer.exe
                    Start-Sleep -Milliseconds 900
                }
            }
        }
    }
    if (-not $copied) { throw "复制 thumbprov.dll 失败：文件被占用" }
} finally {
    Pop-Location
}

$size = [math]::Round((Get-Item -LiteralPath $out).Length / 1KB, 1)
Write-Host "完成: $out"
Write-Host "产物大小: $size KB"

if ($Run) { Start-Process -FilePath $out }