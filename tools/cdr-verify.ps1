# cdr-verify.ps1 —— 用 CorelDRAW 的 COM 自动化取“权威几何”，与本程序的 CDR 解析结果逐对象比对
#
# 用法（pwsh）：
#   .\tools\cdr-verify.ps1 -File "samples\刘萍展架.cdr"
#   可选 -Out 输出报告路径（默认 docs\verify-<文件名>.md）
#
# 原理：
#   1) 让本程序 --cdr-dump 输出全部图元（内容坐标系）
#   2) 让 CorelDRAW 打开同一个文件，逐个 shape 取 GetBoundingBox（cm）
#      注意：GetBoundingBox 的第 3/4 个返回值是宽/高，不是右上角坐标
#   3) 用“面积最大的形状”（通常是页面底色块/展架底板）做锚点，求出
#      内容单位/cm 的比例 k 和纵向偏移，再把 Corel 的 cm 几何换算到内容坐标
#   4) 按 宽高相近 + 位置最近 做匹配，输出每个对象的偏差
#
# 脚本自己打开的 Corel 文档会关掉（不保存）；用户原本开着的原样保留。

param(
    [Parameter(Mandatory = $true)][string]$File,
    [string]$Out = "",
    [int]$Page = 1
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$exe = Join-Path $root 'bin\全能看图王.exe'
$src = if ([System.IO.Path]::IsPathRooted($File)) { $File } else { Join-Path $root $File }
if (-not (Test-Path $src)) { throw "找不到文件: $src" }
$name = [System.IO.Path]::GetFileNameWithoutExtension($src)
if (-not $Out) { $Out = Join-Path $root "docs\verify-$name.md" }

# ---------- 1) 本程序解析结果 ----------
$dumpDir = Join-Path $env:TEMP ("cdrverify_" + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $dumpDir | Out-Null
& $exe --cdr-dump $src $dumpDir 400 2>$null | Out-Null
$dumpFile = Join-Path $dumpDir 'figs.txt'
if (-not (Test-Path $dumpFile)) { throw "本程序 dump 失败" }

$figs = @()
$curPage = 0
foreach ($l in Get-Content $dumpFile) {
    if ($l -match '^==== page (\d+)') { $curPage = [int]$Matches[1]; continue }
    if ($curPage -ne $Page) { continue }
    if ($l -match '^\#(\d+) (shape|image|text) bbox=\(([-0-9.]+),([-0-9.]+) ([0-9.]+)x([0-9.]+)\)') {
        $figs += [pscustomobject]@{
            idx = [int]$Matches[1]; kind = $Matches[2]
            x = [double]$Matches[3]; y = [double]$Matches[4]
            w = [double]$Matches[5]; h = [double]$Matches[6]
        }
    }
}
if ($figs.Count -eq 0) { throw "dump 里没有图元" }

# ---------- 2) CorelDRAW 权威几何 ----------
$app = New-Object -ComObject CorelDRAW.Application
$app.Visible = $true
$doc = $null
$openedByUs = $false
for ($i = 1; $i -le $app.Documents.Count; $i++) {
    $d = $app.Documents.Item($i)
    if ($d.FullName -eq $src) { $doc = $d; break }
}
if (-not $doc) {
    $doc = $app.OpenDocument($src)
    $openedByUs = $true
}
$doc.Unit = 4   # cm
$pg = $doc.Pages.Item($Page)
$sh = $pg.Shapes

$objs = @()
for ($i = 1; $i -le $sh.Count; $i++) {
    $s = $sh.Item($i)
    $x1 = 0.0; $y1 = 0.0; $x2 = 0.0; $y2 = 0.0
    try { $s.GetBoundingBox([ref]$x1, [ref]$y1, [ref]$x2, [ref]$y2) } catch { continue }
    $objs += [pscustomobject]@{
        name = "s$i"; type = [int]$s.Type
        bx = [double]$x1; by = [double]$y1; bw = [double]$x2; bh = [double]$y2
    }
}
if ($openedByUs) { try { $doc.Close() } catch { } }
if ($objs.Count -eq 0) { throw "CorelDRAW 报告里没有对象" }

# ---------- 3) 用最大对象做锚点求比例 ----------
$bigObj = $objs | Sort-Object { $_.bw * $_.bh } -Descending | Select-Object -First 1
$bigFig = $figs | Where-Object { $_.kind -eq 'shape' } | Sort-Object { $_.w * $_.h } -Descending | Select-Object -First 1
if (-not $bigObj -or -not $bigFig) { throw "找不到锚点对象" }
$k = $bigFig.w / $bigObj.bw
$anchorTopCm = $bigObj.by + $bigObj.bh
$offsetY = $bigFig.y + $anchorTopCm * $k     # y_content = offsetY - cm_top * k

# ---------- 4) 匹配 ----------
$rows = @()
$hit = 0; $maxDx = 0.0; $maxDy = 0.0; $miss = 0
foreach ($o in $objs) {
    $cx = $o.bx * $k
    $ctop = $offsetY - ($o.by + $o.bh) * $k
    $cw = $o.bw * $k
    $ch = $o.bh * $k
    $best = $null; $bd = [double]::MaxValue
    foreach ($f in $figs) {
        if ([Math]::Abs($f.w - $cw) -gt ($cw * 0.02 + 6)) { continue }
        if ([Math]::Abs($f.h - $ch) -gt ($ch * 0.02 + 6)) { continue }
        $d = [Math]::Abs($f.x - $cx) + [Math]::Abs($f.y - $ctop)
        if ($d -lt $bd) { $bd = $d; $best = $f }
    }
    if ($best -and $bd -le 120) {
        $hit++
        $dx = $best.x - $cx; $dy = $best.y - $ctop
        if ([Math]::Abs($dx) -gt $maxDx) { $maxDx = [Math]::Abs($dx) }
        if ([Math]::Abs($dy) -gt $maxDy) { $maxDy = [Math]::Abs($dy) }
        $rows += ("{0,-6} t={1}  #{2,-4} {3,-6} dx={4,7:F1} dy={5,7:F1}  w {6:F1}/{7:F1}  h {8:F1}/{9:F1}" -f $o.name, $o.type, $best.idx, $best.kind, $dx, $dy, $cw, $best.w, $ch, $best.h)
    }
    else {
        $miss++
        $rows += ("{0,-6} t={1}  NO-MATCH    want=({2:F1},{3:F1} {4:F1}x{5:F1})" -f $o.name, $o.type, $cx, $ctop, $cw, $ch)
    }
}

# ---------- 5) 报告 ----------
$rep = @()
$rep += "# $name —— CorelDRAW 权威几何核对"
$rep += ""
$rep += "- 文件: $src"
$rep += ("- 锚点: Corel {0} ({1:F2}x{2:F2} cm)  <->  本程序 #{3} ({4:F1}x{5:F1} 单位)" -f $bigObj.name, $bigObj.bw, $bigObj.bh, $bigFig.idx, $bigFig.w, $bigFig.h)
$rep += ("- 比例 k = {0:F4} 单位/cm，纵向偏移 {1:F1}" -f $k, $offsetY)
$rep += ("- 对象 {0} 个：命中 {1}，未命中 {2}；命中项最大偏差 dx={3:F1} dy={4:F1} 单位" -f $objs.Count, $hit, $miss, $maxDx, $maxDy)
$rep += ""
$rep += "    " + ($rows -join "`n    ")
$rep += ""
$rep += "> 未命中的多为群组（t=7，渲染侧按成员拆开）或文本框（Corel 段落框与本程序图元框口径不同）。"
New-Item -ItemType Directory -Force -Path (Split-Path $Out) | Out-Null
[System.IO.File]::WriteAllText($Out, ($rep -join "`n"), [System.Text.Encoding]::UTF8)
Write-Output ("报告: " + $Out)
Write-Output ("对象 {0}，命中 {1}，未命中 {2}，最大偏差 dx={3:F1} dy={4:F1}" -f $objs.Count, $hit, $miss, $maxDx, $maxDy)
