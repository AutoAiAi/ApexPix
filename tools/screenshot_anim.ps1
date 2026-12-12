param(
    [string]$Image = 'F:\万能图片查看器\samples\sample_anim.gif',
    [string]$Out1 = 'F:\万能图片查看器\docs\anim_a.png',
    [string]$Out2 = 'F:\万能图片查看器\docs\anim_b.png',
    [int]$GapMs = 700
)

Add-Type -AssemblyName System.Drawing
Add-Type -Namespace Cap -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
[DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
'@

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
Start-Sleep -Milliseconds 800

function Grab([string]$path) {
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
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    return $ok
}

$ok1 = Grab $Out1
Start-Sleep -Milliseconds $GapMs
$ok2 = Grab $Out2
[void][Cap.U]::SetWindowPos($h, [IntPtr](-2), 0, 0, 0, 0, 0x0001 -bor 0x0002)

# 比较两张图差异像素数
$b1 = New-Object System.Drawing.Bitmap($Out1)
$b2 = New-Object System.Drawing.Bitmap($Out2)
$diff = 0
for ($y = 0; $y -lt $b1.Height; $y += 3) {
    for ($x = 0; $x -lt $b1.Width; $x += 3) {
        if ($b1.GetPixel($x, $y).ToArgb() -ne $b2.GetPixel($x, $y).ToArgb()) { $diff++ }
    }
}
$b1.Dispose(); $b2.Dispose()
Write-Output "printwindow1=$ok1 printwindow2=$ok2 diffSamples=$diff"