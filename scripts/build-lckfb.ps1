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
