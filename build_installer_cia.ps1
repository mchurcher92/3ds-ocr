$ErrorActionPreference = "Stop"

$Root = $PSScriptRoot
$InstDir = Join-Path $Root "3ds_ocr_installer"
$OutDir = Join-Path $Root "installer"
$ToolsDir = Join-Path $Root "tools\cia_tools"
$BuildDir = Join-Path $InstDir "build"

New-Item -ItemType Directory -Force -Path $OutDir, $ToolsDir, $BuildDir | Out-Null

# 1. Ensure makerom.exe and bannertool.exe are cached in tools/cia_tools/
$MakeromExe = Get-ChildItem -Path $ToolsDir -Filter "makerom.exe" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName
$BannertoolExe = Get-ChildItem -Path $ToolsDir -Filter "bannertool.exe" -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName

if (-not $MakeromExe -or -not $BannertoolExe) {
    $env:HTTP_PROXY = $null; $env:HTTPS_PROXY = $null; $env:http_proxy = $null; $env:https_proxy = $null
    if (-not $MakeromExe) {
        Write-Host "=== Downloading makerom (jakcron/Project_CTR v0.19.0) ===" -ForegroundColor Cyan
        $mrZip = Join-Path $ToolsDir "makerom.zip"
        gh release download makerom-v0.19.0 --repo jakcron/Project_CTR --pattern "makerom-v0.19.0-win_x86_64.zip" --dir $ToolsDir --clobber
        if ($LASTEXITCODE -ne 0) { throw "Failed to download makerom" }
        Expand-Archive -Path (Join-Path $ToolsDir "makerom-v0.19.0-win_x86_64.zip") -DestinationPath (Join-Path $ToolsDir "makerom") -Force
        $MakeromExe = Get-ChildItem -Path (Join-Path $ToolsDir "makerom") -Filter "makerom.exe" -Recurse | Select-Object -First 1 -ExpandProperty FullName
    }
    if (-not $BannertoolExe) {
        Write-Host "=== Downloading bannertool (carstene1ns/3ds-bannertool 1.2.3) ===" -ForegroundColor Cyan
        gh release download 1.2.3 --repo carstene1ns/3ds-bannertool --pattern "bannertool-1.2.3-windows.zip" --dir $ToolsDir --clobber
        if ($LASTEXITCODE -ne 0) { throw "Failed to download bannertool" }
        Expand-Archive -Path (Join-Path $ToolsDir "bannertool-1.2.3-windows.zip") -DestinationPath (Join-Path $ToolsDir "bannertool") -Force
        $BannertoolExe = Get-ChildItem -Path (Join-Path $ToolsDir "bannertool") -Filter "bannertool.exe" -Recurse | Select-Object -First 1 -ExpandProperty FullName
    }
}

if (-not $MakeromExe -or -not $BannertoolExe) {
    throw "makerom.exe or bannertool.exe missing in $ToolsDir"
}

# 2. Generate icon.png, banner.png, audio.wav
Write-Host "=== Step 1: Generating CIA Icon & Banner Assets ===" -ForegroundColor Cyan
python (Join-Path $InstDir "assets\make_assets.py")
if ($LASTEXITCODE -ne 0) { throw "make_assets.py failed" }

# 3. Compile ELF & 3DSX via devkitARM Docker
Write-Host "=== Step 2: Building 3ds-ocr-installer.elf & .3dsx ===" -ForegroundColor Cyan
docker run --rm -v "${Root}:/workspace" -w /workspace/3ds_ocr_installer devkitpro/devkitarm:latest sh -c "make clean && make -j4"
if ($LASTEXITCODE -ne 0) { throw "devkitARM build failed" }

# 4. Build banner.bnr & icon.icn with bannertool
Write-Host "=== Step 3: Packaging CIA Banner, Icon & ROM ===" -ForegroundColor Cyan
Push-Location $InstDir
try {
    & $BannertoolExe makebanner -i "assets\banner.png" -a "assets\audio.wav" -o "build\banner.bnr"
    if ($LASTEXITCODE -ne 0) { throw "bannertool makebanner failed" }

    & $BannertoolExe makesmdh -s "3DS OCR Installer" -l "3DS Japanese OCR Installer" -p "mchurcher92" -i "assets\icon.png" -o "build\icon.icn"
    if ($LASTEXITCODE -ne 0) { throw "bannertool makesmdh failed" }

    $CiaPath = Join-Path $OutDir "3ds-ocr-installer.cia"
    & $MakeromExe -f cia -o $CiaPath -elf "3ds-ocr-installer.elf" -rsf "cia.rsf" -icon "build\icon.icn" -banner "build\banner.bnr"
    if ($LASTEXITCODE -ne 0) { throw "makerom failed" }
} finally {
    Pop-Location
}

Copy-Item -Force (Join-Path $InstDir "3ds-ocr-installer.3dsx") (Join-Path $OutDir "3ds-ocr-installer.3dsx")

# 5. Generate FBI QR Code
Write-Host "=== Step 4: Generating FBI QR Code ===" -ForegroundColor Cyan
$CiaUrl = "https://github.com/mchurcher92/3ds-ocr/releases/download/v0.1.0-beta.1/3ds-ocr-installer.cia"
$QrOut = Join-Path $OutDir "fbi_qr_installer.png"
python -c "
import qrcode
img = qrcode.make('$CiaUrl', box_size=10, border=4)
img.save(r'$QrOut')
print('Saved QR code:', r'$QrOut')
"
if ($LASTEXITCODE -ne 0) { throw "QR generation failed" }

Write-Host "=== Build Complete ===" -ForegroundColor Green
Get-ChildItem $OutDir | Format-Table Name, Length -AutoSize
