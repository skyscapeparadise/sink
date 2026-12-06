# make_windows_icon.ps1 - Builds windows/sink.ico, sink.exe's icon, from a
# square PNG (the 1024px Icon Composer export, sink-iOS-Default-1024@1x.png,
# which .gitignore keeps out of the repo).
#
#   powershell -ExecutionPolicy Bypass -File tools\make_windows_icon.ps1 [source.png]
#
# Every size Windows asks for, each resampled from the full-size source
# (bicubic, high quality) rather than from the size above it, and stored as
# PNG inside the .ico, which Windows has read since Vista.

param(
    [string]$Source = (Join-Path $PSScriptRoot "..\sink-iOS-Default-1024@1x.png"),
    [string]$Out = (Join-Path $PSScriptRoot "..\windows\sink.ico")
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Drawing

# 16-48: title bars, the taskbar, Explorer's lists; 64-256: Explorer's large
# views, Alt+Tab and the Start menu at high display scales.
$sizes = 16, 20, 24, 32, 40, 48, 64, 96, 128, 256

$src = [System.Drawing.Image]::FromFile((Resolve-Path $Source))
if ($src.Width -ne $src.Height) { throw "the icon source should be square; this one is $($src.Width)x$($src.Height)" }

$images = foreach ($size in $sizes) {
    $bmp = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
    $attrs = New-Object System.Drawing.Imaging.ImageAttributes
    $attrs.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)  # no dark fringe at the edges
    $g.DrawImage($src, (New-Object System.Drawing.Rectangle 0, 0, $size, $size), 0, 0, $src.Width, $src.Height,
                 [System.Drawing.GraphicsUnit]::Pixel, $attrs)
    $g.Dispose()
    $ms = New-Object System.IO.MemoryStream
    $bmp.Save($ms, [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
    [pscustomobject]@{ Size = $size; Bytes = $ms.ToArray() }
}
$src.Dispose()

# ICONDIR, then one ICONDIRENTRY per image, then the images.
New-Item -ItemType Directory -Force (Split-Path $Out) | Out-Null
$fs = [System.IO.File]::Create($Out)
$w = New-Object System.IO.BinaryWriter $fs
$w.Write([UInt16]0); $w.Write([UInt16]1); $w.Write([UInt16]$images.Count)
$offset = 6 + 16 * $images.Count
foreach ($img in $images) {
    $dim = if ($img.Size -ge 256) { 0 } else { $img.Size }  # 0 means 256
    $w.Write([byte]$dim); $w.Write([byte]$dim); $w.Write([byte]0); $w.Write([byte]0)
    $w.Write([UInt16]1); $w.Write([UInt16]32)
    $w.Write([UInt32]$img.Bytes.Length); $w.Write([UInt32]$offset)
    $offset += $img.Bytes.Length
}
foreach ($img in $images) { $w.Write($img.Bytes) }
$w.Close()
"wrote $Out ($((Get-Item $Out).Length) bytes, $($sizes -join ', ') px)"
