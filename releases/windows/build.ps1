<#
.SYNOPSIS
  Builds, tests, signs and packages sink for Windows: the counterpart of the
  macOS package.sh -> signapp.sh -> makedmg.sh. rainyday's and railroad's
  Windows releases are built the same way.

.DESCRIPTION
  1. Checks the tree is clean (any change would be in the installer but in
     no commit), and reads the version from CMakeLists.txt.
  2. Fetches the Windows dependencies, configures build-release from scratch
     and builds sink, sinkview and the tests.
  3. Runs the quick tests (ctest without the "integration" label, as CI does).
  4. Stages the app folder: sink.exe, sinkview.exe, the DLLs and resources
     beside them in the build, WinSparkle (so this copy updates itself), the
     Visual C++ runtime, and sink's and every bundled library's licence.
     Checks no binary names this machine, and signs sink.exe and sinkview.exe.
  5. Makes the wizard images: windows\installer\wizard.png (a slice of
     backgrounds\sinkpool.mp4) and the app icon, at every display scale.
  6. Compiles releases\windows\sink.iss into Setup, signing it and its
     uninstaller, and checks the signature.

  Output: releases\out\<version>\sink_windows_<version>.exe, and
  build-windows.txt beside it (commit, size, SHA-256). Give the .exe to
  releases/publish_update.sh on the Mac to offer it as an update.

  Signing uses releases\windows\sign.cmd (SSL.com CodeSignTool) with the
  ESIGNER_* environment variables it describes. -SkipSign makes an unsigned
  installer for testing; Windows SmartScreen will warn about it.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File releases\windows\build.ps1 -SkipSign
#>
param(
    [switch]$SkipSign,   # an unsigned installer, for testing
    [switch]$AllowDirty  # package uncommitted changes (for testing only)
)

$ErrorActionPreference = 'Stop'
$Root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$BuildDir = Join-Path $Root 'build-release'
$Built = Join-Path $BuildDir 'Release'

function Step($text) { Write-Host ''; Write-Host $text -ForegroundColor Cyan }
function Info($text) { Write-Host "  - $text" }
function Fail($text) { Write-Host ''; Write-Host "FAILED: $text" -ForegroundColor Red; exit 1 }

# Visual Studio, for its CMake and its copy of the Visual C++ runtime.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { Fail 'Visual Studio 2022 not found (no vswhere.exe)' }
$VS = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VS) { Fail 'Visual Studio with the C++ x64 tools not found' }
$CMakeBin = Join-Path $VS 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin'
$env:PATH = "$CMakeBin;$env:PATH"

function Run($exe) {
    & $exe @args
    if ($LASTEXITCODE -ne 0) { Fail "$exe $($args -join ' ')" }
}

function Sign-File($path) {
    Info "signing $(Split-Path $path -Leaf)"
    & "$PSScriptRoot\sign.cmd" $path
    if ($LASTEXITCODE -ne 0) { Fail "signing $path" }
    Test-Signature $path
}

function Test-Signature($path) {
    $signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($signtool) {
        & $signtool.FullName verify /pa /q $path
        if ($LASTEXITCODE -ne 0) { Fail "$path has no valid signature" }
    } else {
        $sig = Get-AuthenticodeSignature $path
        if ($sig.Status -ne 'Valid') { Fail "$path has no valid signature ($($sig.Status))" }
    }
}

# --- 1. version and tree --------------------------------------------------
Step '1. Version and tree'
$cmake = Get-Content (Join-Path $Root 'CMakeLists.txt') -Raw
if ($cmake -notmatch 'project\(SinkTerminal VERSION ([0-9.]+)') { Fail 'could not read the version from CMakeLists.txt' }
$Version = $Matches[1]
Info "version $Version"

Push-Location $Root
try {
    # fileMode off: a Windows checkout of the macOS scripts shows them as
    # changed by their executable bit alone.
    $dirty = git -c core.fileMode=false status --porcelain
    $commit = git rev-parse --short HEAD
} finally { Pop-Location }
if ($dirty) {
    if (-not $AllowDirty) { Fail "uncommitted changes (commit them, or -AllowDirty for a test build):`n$($dirty -join "`n")" }
    Write-Host '  ! uncommitted changes are being packaged (-AllowDirty)' -ForegroundColor Yellow
    $commit = "$commit plus uncommitted changes"
}
Info "commit $commit"

$OutDir = Join-Path $Root "releases\out\$Version"
$Stage = Join-Path $OutDir 'windows\stage'
$Art = Join-Path $OutDir 'windows\art'
foreach ($dir in $Stage, $Art) {
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }
    New-Item -ItemType Directory -Force $dir | Out-Null
}

# --- 2. build ---------------------------------------------------------------
Step '2. Dependencies and build (release configuration, from scratch)'
$bash = Join-Path $env:ProgramFiles 'Git\bin\bash.exe'
if (-not (Test-Path $bash)) { Fail 'Git Bash not found (vendor\build_windows_deps.sh needs it)' }
Push-Location $Root
try { Run $bash vendor/build_windows_deps.sh } finally { Pop-Location }
# From scratch: only the build folder is deleted.
if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir }
Run cmake -S $Root -B $BuildDir
Run cmake --build $BuildDir --config Release --parallel

# --- 3. tests ---------------------------------------------------------------
Step '3. Tests'
Push-Location $BuildDir
try { Run ctest -C Release -LE integration --output-on-failure } finally { Pop-Location }

# --- 4. stage and sign --------------------------------------------------------
Step '4. Stage and sign'
foreach ($file in 'sink.exe', 'sinkview.exe', 'OpenConsole.exe') { Copy-Item (Join-Path $Built $file) $Stage }
Copy-Item (Join-Path $Built '*.dll') $Stage
Copy-Item -Recurse (Join-Path $Built 'resources') $Stage
# The updater. Only here: a development build never has it beside it.
Copy-Item (Join-Path $Root 'vendor\winsparkle\WinSparkle.dll') $Stage
# The Visual C++ runtime, beside sink.exe rather than installed system-wide
# (Microsoft's "app-local" deployment): no administrator prompt for it, and
# each update brings the runtime sink was built with.
$redist = Get-ChildItem (Join-Path $VS 'VC\Redist\MSVC\*\x64\Microsoft.VC143.CRT') -Directory -ErrorAction SilentlyContinue |
    Sort-Object FullName -Descending | Select-Object -First 1
if (-not $redist) { Fail 'the Visual C++ runtime (VC\Redist\MSVC\...\Microsoft.VC143.CRT) is not in Visual Studio' }
Copy-Item (Join-Path $redist.FullName '*.dll') $Stage
Info "Visual C++ runtime from $($redist.Parent.Parent.Name)"

# Licences: sink's own, and every bundled library's and font's, under the
# names the macOS app uses (releases/package.sh), plus Windows' own. A
# missing one stops the build: shipping a library without the licence text
# it requires isn't allowed.
Copy-Item (Join-Path $Root 'LICENSE') (Join-Path $Stage 'LICENSE.txt')
$Licenses = Join-Path $Stage 'licenses'
New-Item -ItemType Directory -Force $Licenses | Out-Null
$licenseFiles = [ordered]@{
    'vendor\ffmpeg\COPYING.LGPLv2.1'          = 'FFmpeg-COPYING.LGPLv2.1'
    'vendor\ffmpeg\README.sink'               = 'FFmpeg-README.txt'
    'vendor\textstack\HarfBuzz-COPYING'       = 'HarfBuzz-COPYING'
    'vendor\textstack\SDL3_ttf-LICENSE.txt'   = 'SDL3_ttf-LICENSE.txt'
    'vendor\sdl3_image\SDL3_image-LICENSE.txt' = 'SDL3_image-LICENSE.txt'
    'vendor\sdl3\SDL3-LICENSE.txt'            = 'SDL3-LICENSE.txt'
    'vendor\textstack\FreeType-LICENSE.txt'   = 'FreeType-LICENSE.txt'
    'vendor\textstack\libpng-LICENSE'         = 'libpng-LICENSE'
    'vendor\zlib\zlib-LICENSE'                = 'zlib-LICENSE'
    'vendor\shaderc\glslang-LICENSE.txt'      = 'glslang-LICENSE.txt'
    'vendor\shaderc\SPIRV-Cross-LICENSE'      = 'SPIRV-Cross-LICENSE'
    'vendor\tomlplusplus\LICENSE'             = 'tomlplusplus-LICENSE'
    'vendor\conpty\conpty-LICENSE.txt'        = 'ConPTY-LICENSE.txt'
    'vendor\winsparkle\WinSparkle-LICENSE.txt' = 'WinSparkle-LICENSE.txt'
    'fonts\MonaspaceNeon-OFL.txt'             = 'MonaspaceNeon-OFL.txt'
    'fonts\MonaSans-OFL.txt'                  = 'MonaSans-OFL.txt'
    'themes\LICENSES.txt'                     = 'Themes-LICENSES.txt'
}
foreach ($entry in $licenseFiles.GetEnumerator()) {
    $src = Join-Path $Root $entry.Key
    if (-not (Test-Path $src)) { Fail "licence text not found: $($entry.Key)" }
    Copy-Item $src (Join-Path $Licenses $entry.Value)
}
Info "$((Get-ChildItem $Stage -File).Count) files, $($licenseFiles.Count + 1) licences"

# As rainyday's build: nothing shipped may name this machine -- this
# checkout or the home folder, in narrow or wide characters.
$ours = @((Join-Path $Stage 'sink.exe'), (Join-Path $Stage 'sinkview.exe'))
foreach ($binary in $ours) {
    $bytes = [IO.File]::ReadAllBytes($binary)
    foreach ($encoding in [Text.Encoding]::ASCII, [Text.Encoding]::Unicode) {
        $text = $encoding.GetString($bytes)
        foreach ($path in $Root, $env:USERPROFILE) {
            foreach ($form in $path, $path.Replace('\', '/')) {
                if ($text.IndexOf($form, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
                    Fail "$(Split-Path $binary -Leaf) names a build-machine path: $form"
                }
            }
        }
    }
}
Info 'no build-machine paths in sink.exe or sinkview.exe'
if ($SkipSign) {
    Write-Host '  ! not signing (-SkipSign)' -ForegroundColor Yellow
} else {
    foreach ($binary in $ours) { Sign-File $binary }
}

# --- 5. installer art -----------------------------------------------------------
# Inno Setup 6.4's sizes at 100% display scaling are 164x314 (beside the
# Welcome and Finish pages) and 58x58 (the other pages' header); one of each
# per scaling from 100% to 250%, and Setup picks the closest. 24-bit BMP,
# which is what it reads. The tall one is windows\installer\wizard.png
# resampled; the square one is the app icon on the header's white.
Step '5. Installer images'
Add-Type -AssemblyName System.Drawing
function Save-Bmp($source, $width, $height, $path, $matte) {
    $bmp = New-Object System.Drawing.Bitmap $width, $height, ([System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear($matte)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
    # Clamped edges, so the resampling doesn't fade the border.
    $attrs = New-Object System.Drawing.Imaging.ImageAttributes
    $attrs.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)
    $g.DrawImage($source, (New-Object System.Drawing.Rectangle 0, 0, $width, $height),
                 0, 0, $source.Width, $source.Height, [System.Drawing.GraphicsUnit]::Pixel, $attrs)
    $g.Dispose()
    $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Bmp)
    $bmp.Dispose()
}
$wizard = [System.Drawing.Image]::FromFile((Join-Path $Root 'windows\installer\wizard.png'))
$iconFile = Join-Path $Root 'windows\sink.ico'
# The icon's largest image, read straight out of the .ico: it's stored as a
# PNG (tools/make_windows_icon.ps1), which System.Drawing.Icon turns into
# noise.
function Read-LargestIconImage($path) {
    $bytes = [IO.File]::ReadAllBytes($path)
    $count = [BitConverter]::ToUInt16($bytes, 4)
    $best = $null
    for ($i = 0; $i -lt $count; $i++) {
        $entry = 6 + 16 * $i
        $size = if ($bytes[$entry] -eq 0) { 256 } else { $bytes[$entry] }
        if (-not $best -or $size -gt $best.Size) {
            $best = @{ Size = $size; Length = [BitConverter]::ToUInt32($bytes, $entry + 8); Offset = [BitConverter]::ToUInt32($bytes, $entry + 12) }
        }
    }
    $stream = New-Object IO.MemoryStream (, $bytes[$best.Offset..($best.Offset + $best.Length - 1)])
    return [System.Drawing.Image]::FromStream($stream)
}
$icon = Read-LargestIconImage $iconFile
try {
    foreach ($percent in 100, 125, 150, 175, 200, 225, 250) {
        $w = [int][Math]::Round(164 * $percent / 100)
        $h = [int][Math]::Round(314 * $percent / 100)
        $s = [int][Math]::Round(58 * $percent / 100)
        Save-Bmp $wizard $w $h (Join-Path $Art "wizard_$percent.bmp") ([System.Drawing.Color]::Black)
        Save-Bmp $icon $s $s (Join-Path $Art "small_$percent.bmp") ([System.Drawing.Color]::White)
    }
} finally { $wizard.Dispose(); $icon.Dispose() }
Info "$((Get-ChildItem $Art).Count) images"

# --- 6. installer --------------------------------------------------------------
Step '6. Installer'
$iscc = Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6\ISCC.exe'
if (-not (Test-Path $iscc)) { Fail 'Inno Setup 6 not found' }
$defines = @("/DVersion=$Version", "/DStage=$Stage", "/DArt=$Art", "/DIcon=$iconFile", "/DOutputDir=$OutDir")
if (-not $SkipSign) {
    $defines += '/DSign'
    $defines += "/Scodesign=`$q$PSScriptRoot\sign.cmd`$q `$f"
}
& $iscc /Q @defines (Join-Path $PSScriptRoot 'sink.iss')
if ($LASTEXITCODE -ne 0) { Fail 'Inno Setup' }

$Name = "sink_windows_$Version"
$installer = Join-Path $OutDir "$Name.exe"
if (-not $SkipSign) { Test-Signature $installer }
$hash = (Get-FileHash -Algorithm SHA256 $installer).Hash.ToLower()
$size = (Get-Item $installer).Length
@(
    "sink $Version for Windows",
    "commit:    $commit",
    "download:  $Name.exe ($size bytes)",
    "sha256:    $hash",
    "signed:    $(-not $SkipSign) (sink.exe, sinkview.exe, Setup and its uninstaller)",
    "built:     $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
) | Set-Content -Encoding utf8 (Join-Path $OutDir 'build-windows.txt')

Step 'Done'
Info $installer
Info ("{0:N1} MB, SHA-256 {1}" -f ($size / 1MB), $hash)
if ($SkipSign) { Write-Host '  ! unsigned: for testing only' -ForegroundColor Yellow }
