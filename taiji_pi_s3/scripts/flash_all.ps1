param(
    [string]$Port = "COM18",
    [int]$Baud = 921600,
    [ValidateSet("default_reset", "usb_reset", "no_reset")]
    [string]$Before = "usb_reset"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$py = "$env:USERPROFILE\.platformio\penv\Scripts\python.exe"
$idfPy = "$env:USERPROFILE\.platformio\penv\.espidf-5.4.0\Scripts\python.exe"
if (!(Test-Path $idfPy)) { $idfPy = $py }
$esp = "$env:USERPROFILE\.platformio\packages\tool-esptoolpy\esptool.py"
$buildDir = Join-Path $root ".pio\build\taiji-pi-s3"

$srDir = Join-Path $root "managed_components\espressif__esp-sr"
$sdkcfg = Join-Path $root "sdkconfig.taiji-pi-s3"
if ((Test-Path "$srDir\model\movemodel.py") -and (Test-Path $sdkcfg)) {
    Write-Host "[1/3] Packing ESP-SR WakeNet9/VAD models into srmodels.bin..." -ForegroundColor Cyan
    & $idfPy "$srDir\model\movemodel.py" -d1 $sdkcfg -d2 $srDir -d3 $buildDir
}

$bootloader = Join-Path $buildDir "bootloader.bin"
$partitions = Join-Path $buildDir "partitions.bin"
$otadata    = Join-Path $buildDir "ota_data_initial.bin"
$firmware   = Join-Path $buildDir "firmware.bin"
$srmodels   = Join-Path $buildDir "srmodels\srmodels.bin"

if (!(Test-Path $firmware)) {
    throw "Firmware not built yet. Run 'pio run' inside $root first."
}

$argsList = @(
    $esp, "--chip", "esp32s3", "--port", $Port, "--baud", "$Baud",
    "--before", $Before, "--after", "hard_reset",
    "write_flash", "-z",
    "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "16MB",
    "0x0000", $bootloader,
    "0x8000", $partitions,
    "0xf000", $otadata,
    "0x20000", $firmware
)

if (Test-Path $srmodels) {
    $sz = (Get-Item $srmodels).Length
    Write-Host "[2/3] Including srmodels.bin ($sz bytes) at 0x820000..." -ForegroundColor Green
    $argsList += @("0x820000", $srmodels)
} else {
    Write-Host "[2/3] WARNING: srmodels.bin not found — wakeword will report NO_MODEL." -ForegroundColor Yellow
}

Write-Host "[3/3] Flashing Taiji Pi S3 on $Port..." -ForegroundColor Cyan
& $py @argsList
if ($LASTEXITCODE -ne 0) {
    throw "esptool failed with exit code $LASTEXITCODE"
}
Write-Host "DONE! Taiji Pi S3 flashed cleanly." -ForegroundColor Green
