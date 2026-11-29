<#
.SYNOPSIS
  Build and flash helper for LCKFB SZPI ESP32-S3 (muse-gadget-sdk-lckfb).

.EXAMPLE
  .\scripts\build-lckfb.ps1                       # Full idf.py configure + build
  .\scripts\build-lckfb.ps1 -Fast                 # Incremental ninja build (~15s, C/C++ edits only)
  .\scripts\build-lckfb.ps1 -Fast -Flash          # Incremental build + app-only flash to COM10
  .\scripts\build-lckfb.ps1 -Flash -FullFlash     # Full flash (bootloader + partition + app)
#>
param(
  [string]$Profile = 'muse-lckfb-szpi-esp32s3',
  [string]$Port = 'COM10',
  [int]$Baud = 460800,
  [switch]$Fast,
  [switch]$Flash,
  [switch]$FullFlash
)

$ErrorActionPreference = 'Stop'

$repoRoot = Split-Path -Parent $PSScriptRoot
$esp32Dir = Join-Path $repoRoot 'esp32'
$buildDir = Join-Path $esp32Dir "build-$Profile"

$env:IDF_PATH = if ($env:IDF_PATH_V603) { $env:IDF_PATH_V603 } else { 'D:\Espressif\esp-idf-v6.0.3' }
$env:ESP_IDF_VERSION = '6.0.3'
$env:IDF_COMPONENT_CACHE_PATH = if ($env:IDF_COMPONENT_CACHE_PATH) { $env:IDF_COMPONENT_CACHE_PATH } else { 'D:\Espressif\component-cache' }
$env:IDF_TOOLS_PATH = if ($env:IDF_TOOLS_PATH) { $env:IDF_TOOLS_PATH } else { 'D:\Espressif\v6.0.1-tools' }
$env:IDF_PYTHON_ENV_PATH = Join-Path $env:IDF_TOOLS_PATH 'python\8c19b15\venv'

$ninjaExe = Join-Path $env:IDF_TOOLS_PATH 'ninja\1.12.1\ninja.exe'
$portPython = Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
$toolPaths = @(
  (Join-Path $env:IDF_TOOLS_PATH 'cmake\4.0.3\bin'),
  (Join-Path $env:IDF_TOOLS_PATH 'ninja\1.12.1'),
  (Join-Path $env:IDF_TOOLS_PATH 'xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin')
)
$env:Path = ($toolPaths -join ';') + ';' + $env:Path

Set-Location $esp32Dir

function Ensure-CamHalAlignedPatch {
  $camHal = Join-Path $esp32Dir 'managed_components\espressif__esp32-camera\driver\cam_hal.c'
  if (!(Test-Path $camHal)) { return }
  $raw = Get-Content -Raw -Encoding UTF8 $camHal
  if ($raw -match 'aligned_size = \(\(alloc_size \+ 63\)') { return }
  $pattern = '(?s)#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL\(4, 3, 0\).*?CAM_CHECK\(cam_obj->frames\[x\]\.dma != NULL, "frame dma malloc failed", ESP_FAIL\);\s*\}'
  $replacement = @'
        /* Align PSRAM DMA frame buffers to 64-byte cache lines with 64-byte
         * tail padding so GDMA/cache sync never corrupts adjacent TLSF headers. */
        size_t aligned_size = ((alloc_size + 63) & ~(size_t)63) + 64;
        cam_obj->frames[x].fb.buf = (uint8_t *)heap_caps_aligned_alloc(64, aligned_size, _caps);
        CAM_CHECK(cam_obj->frames[x].fb.buf != NULL, "frame buffer malloc failed", ESP_FAIL);
        if (cam_obj->psram_mode) {
            cam_obj->frames[x].fb_offset = 0;
            ESP_LOGI(TAG, "Frame[%d]: Offset: %u, Addr: 0x%08X", x, cam_obj->frames[x].fb_offset, (unsigned) cam_obj->frames[x].fb.buf);
            cam_obj->frames[x].dma = allocate_dma_descriptors(cam_obj->dma_node_cnt, cam_obj->dma_node_buffer_size, cam_obj->frames[x].fb.buf);
            CAM_CHECK(cam_obj->frames[x].dma != NULL, "frame dma malloc failed", ESP_FAIL);
        }
'@
  $patched = [regex]::Replace($raw, $pattern, $replacement, 1)
  if ($patched -ne $raw) {
    [System.IO.File]::WriteAllText($camHal, $patched, (New-Object System.Text.UTF8Encoding($false)))
    Write-Host "Applied 64-byte PSRAM DMA cache-line patch to managed_components/espressif__esp32-camera/driver/cam_hal.c"
    return $true
  }
  return $false
}

[void](Ensure-CamHalAlignedPatch)

if ($Fast) {
  if (!(Test-Path (Join-Path $buildDir 'build.ninja'))) {
    throw "build.ninja not found in $buildDir. Run without -Fast once to configure."
  }
  Write-Host "Running incremental ninja build in $buildDir ..."
  & $ninjaExe -C $buildDir
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} else {
  $defaults = @('sdkconfig.defaults', 'devices/sdkconfig.muse', "devices/sdkconfig.$Profile")
  $localCfg = Join-Path $esp32Dir 'sdkconfig.local'
  if (Test-Path $localCfg) {
    $defaults += 'sdkconfig.local'
    Write-Host "Including local overrides: esp32/sdkconfig.local"
  }
  $defaultsArg = "-DSDKCONFIG_DEFAULTS=$($defaults -join ';')"
  Write-Host "Running idf.py build ($Profile) with IDF_PATH=$env:IDF_PATH ..."
  & $portPython (Join-Path $env:IDF_PATH 'tools\idf.py') `
    -B $buildDir `
    -DIDF_TARGET=esp32s3 `
    -DCCACHE_ENABLE=0 `
    "-DSDKCONFIG=$buildDir/sdkconfig" `
    $defaultsArg `
    build
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
  if (Ensure-CamHalAlignedPatch) {
    & $ninjaExe -C $buildDir
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
  }
}

if ($Flash) {
  if ($FullFlash) {
    Write-Host "Flashing full image to $Port ($Baud baud) ..."
    & $portPython (Join-Path $env:IDF_PATH 'tools\idf.py') -B $buildDir -p $Port -b $Baud flash
    exit $LASTEXITCODE
  } else {
    $appBin = Join-Path $buildDir 'muse-gadget.bin'
    if (!(Test-Path $appBin)) {
      throw "App binary not found: $appBin"
    }
    Write-Host "Flashing app-only ($appBin) to $Port @ 0x20000 ..."
    & $portPython -m esptool --chip esp32s3 -p $Port -b $Baud `
      --before default-reset --after hard-reset write-flash `
      --flash-mode dio --flash-freq 80m --flash-size keep `
      0x20000 $appBin
    exit $LASTEXITCODE
  }
}
