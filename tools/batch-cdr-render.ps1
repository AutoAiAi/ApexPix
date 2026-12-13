$ErrorActionPreference = 'Continue'
$src = 'E:\资料\Corel作品'
$out = 'D:\照片处理\_probe\cdr2020'
$log = Join-Path $out '_run.log'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$exe = 'F:\全能看图王\bin\全能看图王.exe'
$rows = @()
$files = @(Get-ChildItem -LiteralPath $src -Recurse -File -Filter *.cdr | Sort-Object Name)
$total = $files.Count
$i = 0
foreach ($f in $files) {
  $i++
  $safe = ($f.FullName.Substring($src.Length).TrimStart('\') -replace '[\\/:*?"<>|]', '_') -replace '\.cdr$', ''
  $png = Join-Path $out ($safe + '.png')
  $sw = [Diagnostics.Stopwatch]::StartNew()
  try {
    $p = Start-Process -FilePath $exe -ArgumentList @('--thumb-png', $f.FullName, $png, '1400') -PassThru -Wait -WindowStyle Hidden
    $code = $p.ExitCode
  } catch { $code = -99 }
  $sw.Stop()
  $ok = Test-Path -LiteralPath $png
  $len = if ($ok) { (Get-Item -LiteralPath $png).Length } else { 0 }
  $rows += [pscustomobject]@{
    idx   = $i
    file  = $f.Name
    size  = $f.Length
    exit  = $code
    png   = $ok
    bytes = $len
    ms    = [int]$sw.ElapsedMilliseconds
  }
  $line = "[{0}/{1}] {2} exit={3} png={4} {5}KB {6}ms" -f $i, $total, $f.Name, $code, $ok, [int]($len / 1024), [int]$sw.ElapsedMilliseconds
  Write-Output $line
  Add-Content -LiteralPath $log -Value $line -Encoding UTF8
}
$rows | Export-Csv -NoTypeInformation -Encoding UTF8 -Path (Join-Path $out '_result.csv')
$summary = "SUMMARY total={0} ok={1} fail={2}" -f $rows.Count, (@($rows | Where-Object { $_.png }).Count), (@($rows | Where-Object { -not $_.png }).Count)
Write-Output $summary
Add-Content -LiteralPath $log -Value $summary -Encoding UTF8
