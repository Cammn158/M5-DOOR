param(
    [string]$Port = "COM17",
    [int]$Baud = 921600
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$py = "$env:USERPROFILE\.platformio\penv\Scripts\python.exe"
$esp = "$env:USERPROFILE\.platformio\packages\tool-esptoolpy\esptool.py"
$bkDir = Join-Path $root "backup_stock_xiaozhi"

$bootOta0 = Join-Path $bkDir "stock_boot_nvs_ota0.bin"
$assets   = Join-Path $bkDir "stock_assets_8mb.bin"

if (!(Test-Path $bootOta0) -or !(Test-Path $assets)) {
    throw "Backup files not found in $bkDir"
}

Write-Host "Restoring original Xiaozhi v2.6.0 firmware + 8MB assets to $Port..." -ForegroundColor Yellow
& $py $esp --chip esp32s3 --port $Port --baud $Baud `
    --before default_reset --after hard_reset `
    write_flash -z --flash_mode qio --flash_freq 80m --flash_size 16MB `
    0x000000 $bootOta0 `
    0x800000 $assets

Write-Host "Stock Xiaozhi v2.6.0 restored!" -ForegroundColor Green
