# corel-structure.ps1 —— 用 CorelDRAW COM 导出每页对象的 bbox / 隐藏 / PowerClip 状态
# 用法（pwsh）：.\tools\corel-structure.ps1 -File "samples\xxx.cdr" [-Pages "1,2"]
param(
    [Parameter(Mandatory = $true)][string]$File,
    [string]$Pages = "1",
    [string]$Out = ""
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$src = if ([System.IO.Path]::IsPathRooted($File)) { $File } else { Join-Path $root $File }
if (-not (Test-Path $src)) { throw "找不到文件: $src" }
$name = [System.IO.Path]::GetFileNameWithoutExtension($src)
if (-not $Out) { $Out = Join-Path $root "docs\struct-$name.md" }

$app = New-Object -ComObject CorelDRAW.Application
$app.Visible = $true
$doc = $null
$openedByUs = $false
for ($i = 1; $i -le $app.Documents.Count; $i++) {
    $d = $app.Documents.Item($i)
    if ($d.FullName -eq $src) { $doc = $d; break }
}
if (-not $doc) { $doc = $app.OpenDocument($src); $openedByUs = $true }
$doc.Unit = 4   # cm

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("# $name —— CorelDRAW 对象结构（bbox cm / 隐藏 / PowerClip）")

function Dump-Shapes($shapes, $prefix, $depth) {
    for ($i = 1; $i -le $shapes.Count; $i++) {
        $s = $shapes.Item($i)
        $x1 = 0.0; $y1 = 0.0; $x2 = 0.0; $y2 = 0.0
        try { $s.GetBoundingBox([ref]$x1, [ref]$y1, [ref]$x2, [ref]$y2) } catch { continue }
        $hid = ''
        try { $hid = [string]$s.Hidden } catch { $hid = '' }
        $pc = 'no'
        try {
            $pcn = $s.PowerClip.Shapes.Count
            if ($pcn -gt 0) { $pc = "yes($pcn)" }
        } catch { }
        $type = 0
        try { $type = [int]$s.Type } catch { }
        $lines.Add(("{0}{1} t={2} bbox=({3:N2},{4:N2} {5:N2}x{6:N2}) hidden={7} pc={8}" -f `
            $prefix, $i, $type, $x1, $y1, $x2, $y2, $hid, $pc))
        if ($type -eq 7 -and $depth -lt 2) {
            try { Dump-Shapes $s.Shapes "$prefix$i." ($depth + 1) } catch { }
        }
    }
}

$pageList = $Pages.Split(',') | ForEach-Object { [int]$_.Trim() }
foreach ($pn in $pageList) {
    $pg = $doc.Pages.Item($pn)
    $lines.Add("")
    $lines.Add("## 第 $pn 页  对象数=$($pg.Shapes.Count)")
    Dump-Shapes $pg.Shapes "s" 0
}
if ($openedByUs) { try { $doc.Close() } catch { } }
[System.IO.File]::WriteAllLines($Out, $lines, (New-Object System.Text.UTF8Encoding($true)))
"报告: $Out  ($($lines.Count) 行)"
