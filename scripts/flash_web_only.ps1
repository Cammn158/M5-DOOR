param(
    [Parameter(Mandatory = $true)]
    [string]$Port,
    [int]$Baud = 921600,
    [string]$Image = "build/www_fs.bin",
    [string]$Offset = "0x820000"
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $RepoRoot
try {
    $pyCmd = Get-Command py -ErrorAction SilentlyContinue
    if (-not (Test-Path $Image)) {
        Write-Host "Building $Image via scripts/build_web_fs.py..."
        if ($pyCmd) {
            & $pyCmd.Source scripts/build_web_fs.py --out $Image
        } else {
            python scripts/build_web_fs.py --out $Image
        }
        if ($LASTEXITCODE -ne 0) {
            throw "build_web_fs.py failed with exit code $LASTEXITCODE"
        }
    }

    if (-not (Test-Path $Image)) {
        throw "LittleFS image '$Image' not found. Install littlefs-python or mklittlefs first."
    }

    $size = (Get-Item $Image).Length
    if ($size -gt 0x200000) {
        throw "Image '$Image' ($size bytes) exceeds www_fs partition size (2MB = 0x200000)."
    }

    Write-Host "Flashing $Image ($size bytes) to $Port at $Offset..."
    $esptool = Get-Command esptool.py -ErrorAction SilentlyContinue
    $pioPy = "$env:USERPROFILE\.platformio\penv\Scripts\python.exe"
    $pioEsptool = "$env:USERPROFILE\.platformio\packages\tool-esptoolpy\esptool.py"
    if ($esptool) {
        & $esptool.Source --chip esp32 --port $Port --baud $Baud write_flash $Offset $Image
    } elseif ((Test-Path $pioPy) -and (Test-Path $pioEsptool)) {
        & $pioPy $pioEsptool --chip esp32 --port $Port --baud $Baud write_flash $Offset $Image
    } elseif ($pyCmd) {
        & $pyCmd.Source -m esptool --chip esp32 --port $Port --baud $Baud write_flash $Offset $Image
    } else {
        python -m esptool --chip esp32 --port $Port --baud $Baud write_flash $Offset $Image
    }

    if ($LASTEXITCODE -ne 0) {
        throw "esptool failed with exit code $LASTEXITCODE"
    }
    Write-Host "Web UI flash complete (NVS and /data access logs untouched)."
} finally {
    Pop-Location
}
