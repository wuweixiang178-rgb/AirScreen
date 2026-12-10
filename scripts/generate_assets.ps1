# Generates default Apple-style AirScreen.png and multi-size AirScreen.ico
# when building from a clean source checkout where binary assets are absent.
param(
    [string]$OutDir = (Join-Path (Split-Path -Parent $PSScriptRoot) "ui\AirScreen.App\Assets"),
    [switch]$Force
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$pngPath = Join-Path $OutDir "AirScreen.png"
$icoPath = Join-Path $OutDir "AirScreen.ico"

if (-not $Force -and (Test-Path $pngPath) -and (Test-Path $icoPath)) {
    Write-Host "Assets already exist in $OutDir; skipping generation."
    exit 0
}

function New-RoundedRectPath([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $d = $r * 2
    $path.AddArc($x, $y, $d, $d, 180, 90)
    $path.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
    $path.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90)
    $path.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    return $path
}

function New-AirScreenBitmap([int]$size) {
    $bmp = New-Object System.Drawing.Bitmap($size, $size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.Clear([System.Drawing.Color]::Transparent)

    $s = [float]$size
    $pad = $s * 0.06
    $box = $s - 2.0 * $pad
    $bgPath = New-RoundedRectPath $pad $pad $box $box ($box * 0.225)
    $pt1 = New-Object System.Drawing.PointF($pad, $pad)
    $pt2 = New-Object System.Drawing.PointF($pad, ([float]($pad + $box)))
    $c1 = [System.Drawing.Color]::FromArgb(255, 20, 148, 255)
    $c2 = [System.Drawing.Color]::FromArgb(255, 0, 94, 224)
    $grad = New-Object System.Drawing.Drawing2D.LinearGradientBrush($pt1, $pt2, $c1, $c2)
    $g.FillPath($grad, $bgPath)
    $grad.Dispose()
    $bgPath.Dispose()

    # Back primary display (translucent)
    $p1 = New-RoundedRectPath ($s * 0.19) ($s * 0.27) ($s * 0.44) ($s * 0.34) ($s * 0.05)
    $b1 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(145, 255, 255, 255))
    $g.FillPath($b1, $p1)
    $b1.Dispose()
    $p1.Dispose()

    # Front secondary display (crisp white)
    $p2 = New-RoundedRectPath ($s * 0.37) ($s * 0.41) ($s * 0.44) ($s * 0.34) ($s * 0.05)
    $b2 = New-Object System.Drawing.SolidBrush([System.Drawing.Color]::FromArgb(245, 255, 255, 255))
    $g.FillPath($b2, $p2)
    $b2.Dispose()
    $p2.Dispose()

    # Subtle wireless arcs in top-right
    $arcPen = New-Object System.Drawing.Pen([System.Drawing.Color]::FromArgb(220, 255, 255, 255), [Math]::Max(1.4, $s * 0.032))
    $arcPen.StartCap = [System.Drawing.Drawing2D.LineCap]::Round
    $arcPen.EndCap = [System.Drawing.Drawing2D.LineCap]::Round
    $g.DrawArc($arcPen, ($s * 0.62), ($s * 0.19), ($s * 0.18), ($s * 0.18), 265, 95)
    $g.DrawArc($arcPen, ($s * 0.56), ($s * 0.13), ($s * 0.30), ($s * 0.30), 265, 95)
    $arcPen.Dispose()

    $g.Dispose()
    return $bmp
}

$master = New-AirScreenBitmap 256
$master.Save($pngPath, [System.Drawing.Imaging.ImageFormat]::Png)
$master.Dispose()

# Write standard PNG-backed multi-resolution ICO (16, 32, 48, 256)
$sizes = @(16, 32, 48, 256)
$frames = @()
foreach ($sz in $sizes) {
    $b = New-AirScreenBitmap $sz
    $ms = New-Object System.IO.MemoryStream
    $b.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $b.Dispose()
    $frames += ,$ms.ToArray()
    $ms.Dispose()
}

$fs = [System.IO.File]::Create($icoPath)
$bw = New-Object System.IO.BinaryWriter($fs)
$bw.Write([UInt16]0)
$bw.Write([UInt16]1)
$bw.Write([UInt16]$sizes.Count)

$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $sz = $sizes[$i]
    $dimByte = if ($sz -ge 256) { [byte]0 } else { [byte]$sz }
    $bytes = $frames[$i]
    $bw.Write($dimByte)
    $bw.Write($dimByte)
    $bw.Write([byte]0)
    $bw.Write([byte]0)
    $bw.Write([UInt16]1)
    $bw.Write([UInt16]32)
    $bw.Write([UInt32]$bytes.Length)
    $bw.Write([UInt32]$offset)
    $offset += $bytes.Length
}
foreach ($bytes in $frames) {
    $bw.Write($bytes)
}
$bw.Flush()
$bw.Dispose()
$fs.Dispose()
Write-Host "Generated $pngPath and $icoPath"
