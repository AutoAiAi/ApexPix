param([string]$SrcDir = 'F:\全能看图王\samples', [string]$OutDir = 'D:\照片处理\_probe\sampref3')
# 按「目标页面 = 稿件包围盒」导出整页 PDF，再转 1400px PNG。
# 不能直接用 PublishRange=2（按选区）：页面尺寸小于选区时 Corel 会把超出部分裁掉，
# 无线开关说明书（分控）就是这样只导出了 309x237pt 的一角，拿它当参照会把分数算歪。
$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$files = @(Get-ChildItem -LiteralPath $SrcDir -File -Filter *.cdr | Sort-Object Name)
Get-Process | Where-Object { $_.ProcessName -like '*Corel*' } | Stop-Process -Force
Start-Sleep -Seconds 2
$app = New-Object -ComObject CorelDRAW.Application
$app.Visible = $false
$i = 0
foreach ($f in $files) {
  $i++
  $pdf = Join-Path $OutDir ($f.BaseName + '.pdf')
  try {
    $doc = $app.OpenDocument($f.FullName)
    $pg = $doc.Pages.Item(1)
    $bb = $pg.GetObjectsBoundingBox($false, $true)
    # 页面原点固定在 (0,0)，所以页面尺寸要取到包围盒的右/上边才不裁内容
    $w = [double]$bb.Right
    $h = [double]$bb.Top
    if ($w -le 0 -or $h -le 0) { throw "bad bbox $($bb.Width)x$($bb.Height)" }
    $pg.SetSize($w, $h)
    $doc.PDFSettings.PublishRange = 1      # 1 = 整页
    if (Test-Path -LiteralPath $pdf) { Remove-Item -LiteralPath $pdf -Force }
    $doc.PublishToPDF($pdf)
    $doc.Close()
    "[{0}/{1}] {2} bbox={3:N2}x{4:N2}in page={5:N0}x{6:N0}pt" -f $i, $files.Count, $f.BaseName, $bb.Width, $bb.Height, ($w * 72), ($h * 72)
  } catch {
    "[{0}/{1}] {2} FAIL {3}" -f $i, $files.Count, $f.BaseName, $_.Exception.Message
    try { $app.CloseAllDocuments() } catch {}
  }
}
$app.Quit()
'DONE'
