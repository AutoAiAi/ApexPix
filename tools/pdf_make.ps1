# 生成一个结构合法的测试 PDF：把一张 JPEG 作为 DCTDecode 图像铺满整页
param(
    [Parameter(Mandatory = $true)][string]$Jpeg,
    [Parameter(Mandatory = $true)][string]$Out,
    [int]$PageW = 595,
    [int]$PageH = 420,
    [int]$DeclW = 0,
    [int]$DeclH = 0
)

$ErrorActionPreference = 'Stop'
$jpg = [System.IO.File]::ReadAllBytes($Jpeg)

# 从 JPEG 头里读真实尺寸
$i = 2
$imgW = 0; $imgH = 0
while ($i -lt $jpg.Length - 9) {
    if ($jpg[$i] -ne 0xFF) { $i++; continue }
    $m = $jpg[$i + 1]
    if ($m -eq 0xC0 -or $m -eq 0xC1 -or $m -eq 0xC2) {
        $imgH = ($jpg[$i + 5] -shl 8) + $jpg[$i + 6]
        $imgW = ($jpg[$i + 7] -shl 8) + $jpg[$i + 8]
        break
    }
    if ($m -eq 0xD8 -or $m -eq 0xD9) { $i += 2; continue }
    $len = ($jpg[$i + 2] -shl 8) + $jpg[$i + 3]
    $i += 2 + $len
}
if ($DeclW -gt 0 -and $DeclH -gt 0) { $imgW = $DeclW; $imgH = $DeclH } elseif ($imgW -eq 0) { throw "无法从 JPEG 读取尺寸" }

$enc = [System.Text.Encoding]::GetEncoding(28591)  # latin1，字节直通
$ms = New-Object System.IO.MemoryStream
$bw = New-Object System.IO.BinaryWriter($ms)

function W([string]$s) { $b = $enc.GetBytes($s); $bw.Write($b) }
function WBytes([byte[]]$b) { $bw.Write($b) }

W "%PDF-1.4`n"
$offsets = @{}

$offsets[1] = $ms.Position
W "1 0 obj`n<< /Type /Catalog /Pages 2 0 R >>`nendobj`n"

$offsets[2] = $ms.Position
W "2 0 obj`n<< /Type /Pages /Kids [3 0 R] /Count 1 >>`nendobj`n"

$offsets[3] = $ms.Position
W "3 0 obj`n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 $PageW $PageH] /Resources << /XObject << /Im0 5 0 R >> >> /Contents 4 0 R >>`nendobj`n"

$content = "q $PageW 0 0 $PageH 0 0 cm /Im0 Do Q"
$offsets[4] = $ms.Position
W "4 0 obj`n<< /Length $($content.Length) >>`nstream`n$content`nendstream`nendobj`n"

$offsets[5] = $ms.Position
W "5 0 obj`n<< /Type /XObject /Subtype /Image /Width $imgW /Height $imgH /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length $($jpg.Length) >>`nstream`n"
WBytes $jpg
W "`nendstream`nendobj`n"

$xrefPos = $ms.Position
W "xref`n0 6`n"
W "0000000000 65535 f `n"
for ($k = 1; $k -le 5; $k++) {
    W ("{0:D10} 00000 n `n" -f $offsets[$k])
}
W "trailer`n<< /Size 6 /Root 1 0 R >>`nstartxref`n$xrefPos`n%%EOF`n"

$bw.Flush()
[System.IO.File]::WriteAllBytes($Out, $ms.ToArray())
Write-Host "wrote $Out ($($ms.Length) bytes, image ${imgW}x${imgH})"

