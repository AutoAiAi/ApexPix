param(
    [string]$Image = 'C:\Windows\Web\Wallpaper\Theme1\img13.jpg',
    [string]$Out = 'F:\万能图片查看器\docs\crop_mode.png',
    [int]$X1 = 460, [int]$Y1 = 210, [int]$X2 = 1010, [int]$Y2 = 690
)

Add-Type -AssemblyName System.Drawing
Add-Type -Namespace Cap -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
[DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
'@

function LP([int]$x, [int]$y) { return [IntPtr](($y -shl 16) -bor ($x -band 0xFFFF)) }

$exe = 'F:\万能图片查看器\bin\全能看图王.exe'
Get-Process -Name '全能看图王' -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 300
$p = Start-Process -FilePath $exe -ArgumentList $Image -PassThru
Start-Sleep -Seconds 2
$p.Refresh()
$h = $p.MainWindowHandle
if ($h -eq 0) { Start-Sleep -Seconds 2; $p.Refresh(); $h = $p.MainWindowHandle }
if ($h -eq 0) { throw '窗口未创建' }

[void][Cap.U]::SetWindowPos($h, [IntPtr](-1), 0, 0, 0, 0, 0x0001 -bor 0x0002 -bor 0x0040)
[void][Cap.U]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 700

# 进入裁剪模式
[void][Cap.U]::PostMessage($h, 0x0100, [IntPtr]0x43, [IntPtr]0)
Start-Sleep -Milliseconds 400

# 拖出裁剪框
[void][Cap.U]::PostMessage($h, 0x0201, [IntPtr]1, (LP $X1 $Y1))
Start-Sleep -Milliseconds 120
for ($i = 1; $i -le 8; $i++) {
    $x = $X1 + [int](($X2 - $X1) * $i / 8)
    $y = $Y1 + [int](($Y2 - $Y1) * $i / 8)
    [void][Cap.U]::PostMessage($h, 0x0200, [IntPtr]1, (LP $x $y))
    Start-Sleep -Milliseconds 60
}
[void][Cap.U]::PostMessage($h, 0x0202, [IntPtr]0, (LP $X2 $Y2))
Start-Sleep -Milliseconds 500

$r = New-Object Cap.U+RECT
[void][Cap.U]::GetWindowRect($h, [ref]$r)
$w = $r.Right - $r.Left
$ht = $r.Bottom - $r.Top
$bmp = New-Object System.Drawing.Bitmap($w, $ht)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$hdc = $g.GetHdc()
$ok = [Cap.U]::PrintWindow($h, $hdc, 2)
$g.ReleaseHdc($hdc)
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()

[void][Cap.U]::SetWindowPos($h, [IntPtr](-2), 0, 0, 0, 0, 0x0001 -bor 0x0002)
Write-Output "captured $Out printwindow=$ok"