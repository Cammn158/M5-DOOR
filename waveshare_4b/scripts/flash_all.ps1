param(
    [string]$Port = "COM17",
    [int]$Baud = 921600
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$py = "$env:USERPROFILE\.platformio\penv\Scripts\python.exe"
$idfPy = "$env:USERPROFILE\.platformio\penv\.espidf-5.4.0\Scripts\python.exe"
$esp = "$env:USERPROFILE\.platformio\packages\tool-esptoolpy\esptool.py"
$buildDir = Join-Path $root ".pio\build\waveshare-4b"

Write-Host "[1/4] Packing web_ui into www_fs.bin..." -ForegroundColor Cyan
& $py (Join-Path $root "scripts\build_web_fs.py")

$srDir = Join-Path $root "managed_components\espressif__esp-sr"
$sdkcfg = Join-Path $root "sdkconfig.waveshare-4b"
if ((Test-Path "$srDir\model\movemodel.py") -and (Test-Path $sdkcfg)) {
    Write-Host "[2/4] Packing ESP-SR WakeNet9/VAD/NS models into srmodels.bin..." -ForegroundColor Cyan
    & $idfPy "$srDir\model\movemodel.py" -d1 $sdkcfg -d2 $srDir -d3 $buildDir
}

$bootloader = Join-Path $buildDir "bootloader.bin"
$partitions = Join-Path $buildDir "partitions.bin"
$otadata    = Join-Path $buildDir "ota_data_initial.bin"
$firmware   = Join-Path $buildDir "firmware.bin"
$wwwFs      = Join-Path $root "build\www_fs.bin"
$srmodels   = Join-Path $buildDir "srmodels\srmodels.bin"

if (!(Test-Path $firmware)) {
    throw "Firmware not built yet. Run 'pio run' inside $root first."
}

$argsList = @(
    $esp, "--chip", "esp32s3", "--port", $Port, "--baud", "$Baud",
    "--before", "default_reset", "--after", "hard_reset",
    "write_flash", "-z",
    "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB",
    "0x0000", $bootloader,
    "0x8000", $partitions,
    "0xd000", $otadata,
    "0x20000", $firmware,
    "0x7E0000", $wwwFs
)

if (Test-Path $srmodels) {
    Write-Host "[3/4] Including srmodels.bin at 0xA00000..." -ForegroundColor Green
    $argsList += @("0xA00000", $srmodels)
}

Write-Host "[4/4] Flashing Waveshare ESP32-S3-Touch-LCD-4B on $Port..." -ForegroundColor Cyan
& $py @argsList
Write-Host "DONE! Waveshare 4B flashed cleanly." -ForegroundColor Green
