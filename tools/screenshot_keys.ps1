param(
    [string]$Image = '',
    [string]$Out = 'F:\万能图片查看器\docs\shot.png',
    [string]$Keys = '',
    [string]$Vks = '',
    [int]$WaitMs = 700
)

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
Add-Type -Namespace Cap -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
[DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
[DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
[DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
[DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l);
[StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
'@

$exe = 'F:\万能图片查看器\bin\全能看图王.exe'
Get-Process -Name '全能看图王' -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 300
$p = if ($Image) { Start-Process -FilePath $exe -ArgumentList $Image -PassThru } else { Start-Process -FilePath $exe -PassThru }
Start-Sleep -Seconds 2
$p.Refresh()
$h = $p.MainWindowHandle
if ($h -eq 0) { Start-Sleep -Seconds 2; $p.Refresh(); $h = $p.MainWindowHandle }
if ($h -eq 0) { throw '窗口未创建' }

[void][Cap.U]::SetWindowPos($h, [IntPtr](-1), 0, 0, 0, 0, 0x0001 -bor 0x0002 -bor 0x0040)
[void][Cap.U]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 600

if ($Keys) {
    foreach ($k in $Keys.Split(',')) {
        [System.Windows.Forms.SendKeys]::SendWait($k)
        Start-Sleep -Milliseconds 250
    }
}
if ($Vks) {
    foreach ($k in $Vks.Split(',')) {
        $code = [Convert]::ToInt32($k, 16)
        [void][Cap.U]::PostMessage($h, 0x0100, [IntPtr]$code, [IntPtr]0)
        Start-Sleep -Milliseconds 350
    }
}
Start-Sleep -Milliseconds $WaitMs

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
Write-Output "captured $Out (${w}x${ht}) printwindow=$ok"