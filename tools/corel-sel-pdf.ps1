param([string]$SrcDir = 'F:\全能看图王\samples', [string]$OutDir = 'D:\照片处理\_probe\sampref2')
$ErrorActionPreference = 'Continue'
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$files = @(Get-ChildItem -LiteralPath $SrcDir -File -Filter *.cdr | Sort-Object Name)
$app = New-Object -ComObject CorelDRAW.Application
$app.Visible = $false
$i = 0
foreach ($f in $files) {
  $i++
  $pdf = Join-Path $OutDir ($f.BaseName + '.pdf')
  $sw = [Diagnostics.Stopwatch]::StartNew()
  try {
    $doc = $app.OpenDocument($f.FullName)
    $pg = $doc.Pages.Item(1)
    $n = $pg.Shapes.Count
    $arr = New-Object System.Collections.ArrayList
    for ($k = 1; $k -le $n; $k++) { [void]$arr.Add($pg.Shapes.Item($k)) }
    $doc.ClearSelection()
    if ($arr.Count -gt 0) { $doc.CreateSelection($arr.ToArray()) }
    $doc.PDFSettings.PublishRange = 2   # 2 = 按选区导出，页面自动收紧到对象包围盒
    $doc.PublishToPDF($pdf)
    $sw.Stop()
    "[{0}/{1}] {2} shapes={3} pdf={4} {5}KB {6}ms" -f $i, $files.Count, $f.BaseName, $n, (Test-Path $pdf), [int]((Get-Item -LiteralPath $pdf -ErrorAction SilentlyContinue).Length / 1024), [int]$sw.ElapsedMilliseconds
    $doc.ClearSelection()
    $doc.Close()
  } catch {
    "[{0}/{1}] {2} FAIL {3}" -f $i, $files.Count, $f.BaseName, $_.Exception.Message
    try { $app.CloseAllDocuments() } catch {}
  }
}
$app.Quit()
'DONE'
