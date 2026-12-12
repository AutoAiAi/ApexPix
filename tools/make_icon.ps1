# 生成应用图标 src\app.ico（多尺寸，PNG 压缩帧）
Add-Type -AssemblyName System.Drawing
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$icoPath = Join-Path $root 'src\app.ico'
$tmp = Join-Path $env:TEMP ('ico_' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tmp -Force | Out-Null

$sizes = @(256, 128, 64, 48, 32, 16)

foreach ($size in $sizes) {
    $s = [double]$size
    $bmp = [System.Drawing.Bitmap]::new($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)

    $pad = $s * 0.045
    $boxX = $pad; $boxY = $pad
    $boxW = $s - 2.0 * $pad; $boxH = $boxW
    $boxR = $boxX + $boxW; $boxB = $boxY + $boxH
    $d = $s * 0.46

    $path = [System.Drawing.Drawing2D.GraphicsPath]::new()
    $path.AddArc([float]$boxX, [float]$boxY, [float]$d, [float]$d, 180, 90)
    $path.AddArc([float]($boxR - $d), [float]$boxY, [float]$d, [float]$d, 270, 90)
    $path.AddArc([float]($boxR - $d), [float]($boxB - $d), [float]$d, [float]$d, 0, 90)
    $path.AddArc([float]$boxX, [float]($boxB - $d), [float]$d, [float]$d, 90, 90)
    $path.CloseFigure()

    $p1 = [System.Drawing.PointF]::new([float]$boxX, [float]$boxY)
    $p2 = [System.Drawing.PointF]::new([float]$boxR, [float]$boxB)
    $brush = [System.Drawing.Drawing2D.LinearGradientBrush]::new($p1, $p2,
        [System.Drawing.Color]::FromArgb(255, 98, 154, 255),
        [System.Drawing.Color]::FromArgb(255, 36, 96, 214))
    $g.FillPath($brush, $path)

    $lw = [float][Math]::Max(1.3, $s * 0.055)
    $pen = [System.Drawing.Pen]::new([System.Drawing.Color]::White, $lw)
    $pen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $pen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $pen.LineJoin = [System.Drawing.Drawing2D.LineJoin]::Round

    $fx = $s * 0.235; $fy = $s * 0.275
    $fw = $s * 0.53;  $fh = $s * 0.45
    $fr = $s * 0.085; $fd = $fr * 2

    $fp = [System.Drawing.Drawing2D.GraphicsPath]::new()
    $fp.AddArc([float]$fx, [float]$fy, [float]$fd, [float]$fd, 180, 90)
    $fp.AddArc([float]($fx + $fw - $fd), [float]$fy, [float]$fd, [float]$fd, 270, 90)
    $fp.AddArc([float]($fx + $fw - $fd), [float]($fy + $fh - $fd), [float]$fd, [float]$fd, 0, 90)
    $fp.AddArc([float]$fx, [float]($fy + $fh - $fd), [float]$fd, [float]$fd, 90, 90)
    $fp.CloseFigure()
    $g.DrawPath($pen, $fp)

    $sun = [System.Drawing.SolidBrush]::new([System.Drawing.Color]::White)
    $g.FillEllipse($sun, [float]($s * 0.325), [float]($s * 0.35), [float]($s * 0.095), [float]($s * 0.095))

    $pts = [System.Drawing.PointF[]]@(
        [System.Drawing.PointF]::new([float]($s * 0.29), [float]($s * 0.655)),
        [System.Drawing.PointF]::new([float]($s * 0.435), [float]($s * 0.505)),
        [System.Drawing.PointF]::new([float]($s * 0.545), [float]($s * 0.605)),
        [System.Drawing.PointF]::new([float]($s * 0.635), [float]($s * 0.525)),
        [System.Drawing.PointF]::new([float]($s * 0.715), [float]($s * 0.655))
    )
    $g.DrawLines($pen, $pts)

    $g.Dispose()
    $file = Join-Path $tmp ("icon_{0}.png" -f $size)
    $bmp.Save($file, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    Write-Output ("  {0}px -> {1} bytes" -f $size, (Get-Item -LiteralPath $file).Length)
}

$datas = @()
foreach ($size in $sizes) {
    $file = Join-Path $tmp ("icon_{0}.png" -f $size)
    $datas += , [System.IO.File]::ReadAllBytes($file)
}

$fs = [System.IO.File]::Create($icoPath)
$bw = [System.IO.BinaryWriter]::new($fs)
$bw.Write([UInt16]0)
$bw.Write([UInt16]1)
$bw.Write([UInt16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $sz = $sizes[$i]
    $b = 0
    if ($sz -lt 256) { $b = $sz }
    $len = ([byte[]]$datas[$i]).Length
    $bw.Write([Byte]$b)
    $bw.Write([Byte]$b)
    $bw.Write([Byte]0)
    $bw.Write([Byte]0)
    $bw.Write([UInt16]1)
    $bw.Write([UInt16]32)
    $bw.Write([UInt32]$len)
    $bw.Write([UInt32]$offset)
    $offset += $len
}
foreach ($d in $datas) { $bw.Write([byte[]]$d) }
$bw.Flush()
$bw.Dispose()
$fs.Dispose()

Remove-Item -LiteralPath $tmp -Recurse -Force
Write-Output ("icon -> {0} ({1} bytes)" -f $icoPath, (Get-Item -LiteralPath $icoPath).Length)