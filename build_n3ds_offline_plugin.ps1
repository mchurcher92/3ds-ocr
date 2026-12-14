# 3DS CTRPF New 3DS Offline OCR Plugin Build Script (Host .3gx + Hot-Reloadable Payload)
$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$CtrpfLibDir = Join-Path $ScriptDir "CTRPluginFramework_Hb\Library"
$PluginDir = Join-Path $ScriptDir "3gx_plugin_n3ds_offline"
$PluginLibCtrpfDir = Join-Path $PluginDir "libctrpf"
$TargetName = "default.3gx"
$PayloadName = "ocr_payload.bin"
$OutDir = Join-Path $ScriptDir "n3ds_offline"
$LocalTarget = Join-Path $OutDir $TargetName
$LocalAlias = Join-Path $OutDir "default_n3ds_offline.3gx"
$LocalPayload = Join-Path $OutDir "ocr_payload_n3ds_offline.bin"
$SdPackPayload = Join-Path $OutDir "sd_pack\luma\ocr_offline\ocr_payload.bin"

Write-Host "=== Step 1: Syncing Homebrew-Patched libctrpf Headers & Static Library ==="
$BuiltLib = Join-Path $CtrpfLibDir "lib\libctrpf.a"
if (-not (Test-Path $BuiltLib)) {
    Write-Host "Building CTRPluginFramework_Hb/Library/lib/libctrpf.a..."
    docker run --rm --network=none --cap-drop=ALL -v "${CtrpfLibDir}:/build" -w /build pablomk7/libctrpf:0.8.0@sha256:9fcb41206d6dbd0e68e76fde51bff5cd8cef16fcc1bdefdf5246a3d6096a83a5 sh -c "make clean && make -j8 lib/libctrpf.a"
    if ($LASTEXITCODE -ne 0) {
        Write-Error "libctrpf build failed with exit code $LASTEXITCODE"
        exit $LASTEXITCODE
    }
}
Copy-Item -Path (Join-Path $CtrpfLibDir "include\*") -Destination (Join-Path $PluginLibCtrpfDir "include") -Recurse -Force
Copy-Item -Path $BuiltLib -Destination (Join-Path $PluginLibCtrpfDir "lib\libctrpf.a") -Force

# Compute deterministic HOST_BUILD_ID from Host-side inputs so unchanged Host stays compatible
$sha = [System.Security.Cryptography.SHA256]::Create()
$hostInputs = @(
    (Join-Path $PluginDir "Sources\main.cpp"),
    (Join-Path $PluginDir "Sources\host_keep.cpp"),
    (Join-Path $PluginDir "Includes\payload_abi.hpp"),
    (Join-Path $PluginDir "3gx.ld"),
    (Join-Path $PluginLibCtrpfDir "lib\libctrpf.a")
)
foreach ($hf in $hostInputs) {
    $b = [System.IO.File]::ReadAllBytes($hf)
    $sha.TransformBlock($b, 0, $b.Length, $b, 0) | Out-Null
}
$sha.TransformFinalBlock([byte[]]@(), 0, 0) | Out-Null
$hostBuildId = "0x" + ([System.BitConverter]::ToString($sha.Hash, 0, 4) -replace "-", "")
$payloadStamp = (Get-Date).ToUniversalTime().ToString("yyyyMMdd-HHmmss")
Write-Host "Host Build ID: $hostBuildId | Payload Stamp: $payloadStamp"

Write-Host "=== Step 2: Building N3DS Offline Host (.3gx) + Payload ($PayloadName) ==="
docker run --rm --network=none --cap-drop=ALL -v "${PluginDir}:/build" -w /build pablomk7/libctrpf:0.8.0@sha256:9fcb41206d6dbd0e68e76fde51bff5cd8cef16fcc1bdefdf5246a3d6096a83a5 sh -c "make clean && make -j8 HOST_BUILD_ID=$hostBuildId PAYLOAD_STAMP=$payloadStamp all"
if ($LASTEXITCODE -ne 0) {
    Write-Error "Plugin build failed with exit code $LASTEXITCODE"
    exit $LASTEXITCODE
}

$BuiltFile = Join-Path $PluginDir $TargetName
$BuiltPayload = Join-Path $PluginDir $PayloadName
if (-not (Test-Path $BuiltFile)) {
    Write-Error "Expected build artifact not found: $BuiltFile"
    exit 1
}
if (-not (Test-Path $BuiltPayload)) {
    Write-Error "Expected payload artifact not found: $BuiltPayload"
    exit 1
}

Write-Host "=== Step 3: Patching allowHomebrewLoad Flag (0x200) in 3GX Header ==="
$bytes = [System.IO.File]::ReadAllBytes($BuiltFile)
$magic = [System.Text.Encoding]::ASCII.GetString($bytes, 0, 8)
if ($magic -ne '3GX$0002') {
    Write-Error "Unexpected 3GX magic '$magic' in $BuiltFile"
    exit 1
}

$oldFlags = [System.BitConverter]::ToUInt32($bytes, 0x30)
$newFlags = $oldFlags -bor 0x200
$flagBytes = [System.BitConverter]::GetBytes([uint32]$newFlags)
[Array]::Copy($flagBytes, 0, $bytes, 0x30, 4)
[System.IO.File]::WriteAllBytes($BuiltFile, $bytes)
Write-Host ("Patched _3gx_Infos.flags @ 0x30: 0x{0:X8} -> 0x{1:X8}" -f $oldFlags, $newFlags)

Write-Host "=== Step 4: Deploying to n3ds_offline/ Directory ==="
if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}
Copy-Item -Path $BuiltFile -Destination $LocalTarget -Force
Copy-Item -Path $BuiltFile -Destination $LocalAlias -Force
Copy-Item -Path $BuiltPayload -Destination $LocalPayload -Force
$sdPackDir = Split-Path -Parent $SdPackPayload
if (-not (Test-Path $sdPackDir)) {
    New-Item -ItemType Directory -Path $sdPackDir -Force | Out-Null
}
Copy-Item -Path $BuiltPayload -Destination $SdPackPayload -Force

$LocalSize = (Get-Item $LocalTarget).Length
$PayloadSize = (Get-Item $LocalPayload).Length
Write-Host "Successfully deployed Host: $LocalTarget ($LocalSize bytes)"
Write-Host "Successfully deployed alias: $LocalAlias"
Write-Host "Successfully deployed Payload: $LocalPayload ($PayloadSize bytes)"
Write-Host "Successfully deployed SD Pack Payload: $SdPackPayload"

$SlimParam = Join-Path $ScriptDir "slim\user_param.bin"
$LocalParam = Join-Path $OutDir "user_param.bin"
if (Test-Path $SlimParam) {
    Copy-Item -Path $SlimParam -Destination $LocalParam -Force
}

Write-Host "=== N3DS Offline Plugin Build Complete! ==="
