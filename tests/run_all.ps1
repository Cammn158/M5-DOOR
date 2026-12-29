param(
    [string]$Gxx = "C:\msys64\ucrt64\bin\g++.exe",
    [string]$Python = "py"
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Push-Location $RepoRoot

try {
    $BinDir = Join-Path $RepoRoot "build\test_bin"
    if (-not (Test-Path $BinDir)) {
        New-Item -ItemType Directory -Path $BinDir -Force | Out-Null
    }

    Write-Host "=== [1/5] Web UI Gzip & Budget Check ==="
    py scripts/build_web_fs.py --verify-only
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "`n=== [2/5] Host C++ Compilation & Execution (g++ -std=c++17) ==="
    if (-not (Test-Path $Gxx)) {
        Write-Error "g++ not found at $Gxx"
        exit 1
    }

    $Includes = @(
        "-Itests/stubs",
        "-Imain/include",
        "-Imain/include/contracts",
        "-Imain/lab_door",
        "-Imain/xiaozhi",
        "-Iatoms3r_cam/main"
    )
    $Flags = @("-std=c++17", "-Wall", "-Wextra", "-O2", "-static")

    $StubSources = @(
        "tests/stubs/cJSON.cc",
        "tests/stubs/host_stubs.cc"
    )
    $DoorSources = @(
        "main/lab_door/door_config.cc",
        "main/lab_door/door_auth.cc",
        "main/lab_door/door_schedule.cc",
        "main/lab_door/relay_controller.cc",
        "main/lab_door/access_logger.cc",
        "main/lab_door/face_access.cc",
        "main/lab_door/nuc_hub_client.cc"
    )
    $XiaozhiCamSources = @(
        "main/xiaozhi/lab_mcp_tools.cc",
        "main/xiaozhi/xiaozhi_client.cc",
        "main/xiaozhi/ota_manager.cc",
        "main/xiaozhi/server_agent_sync.cc",
        "atoms3r_cam/main/face_store.cc",
        "atoms3r_cam/main/face_intent_gate.cc",
        "atoms3r_cam/main/grove_uart_proto.cc",
        "atoms3r_cam/main/door_policy.cc"
    )

    $DoorExe = Join-Path $BinDir "test_door_sec.exe"
    Write-Host "Compiling test_door_sec.exe..."
    & $Gxx @Flags @Includes "tests/test_door_sec.cc" @DoorSources @StubSources -o $DoorExe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    Write-Host "Running test_door_sec.exe..."
    & $DoorExe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    $XzCamExe = Join-Path $BinDir "test_xiaozhi_and_cam.exe"
    Write-Host "`nCompiling test_xiaozhi_and_cam.exe..."
    & $Gxx @Flags @Includes "tests/test_xiaozhi_and_cam.cc" @XiaozhiCamSources @StubSources -o $XzCamExe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    Write-Host "Running test_xiaozhi_and_cam.exe..."
    & $XzCamExe
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "`n=== [3/5] Static Security, MCP, REST Parity & NUC Hub Audit ==="
    py tests/verify_security_parity.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    py tests/test_nuc_hub.py
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

    Write-Host "`n=== [4/5] Panel assistant & NUC Hub music ==="
    & $Python -c "import pytest, fastapi, uvicorn, httpx"
    if ($LASTEXITCODE -eq 0) {
        & $Python tests/test_nuc_music.py
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & $Python -m pytest -q tests/panel_assist
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } else {
        Write-Warning "SKIPPED: '$Python' needs pytest, httpx and the packages in nuc_hub/requirements.txt"
    }

    Write-Host "`n=== [5/5] ESP-IDF & USB Hardware Environment Probe ==="
    $idfCmd = Get-Command idf.py -ErrorAction SilentlyContinue
    if ($idfCmd) {
        Write-Host "idf.py found: $($idfCmd.Source)"
    } else {
        Write-Host "idf.py: NOT FOUND on PATH"
    }
    Write-Host "IDF_PATH: $($env:IDF_PATH)"
    foreach ($candidate in @("C:\Espressif", "D:\Espressif", (Join-Path $env:USERPROFILE ".espressif"))) {
        Write-Host "ESP-IDF path '$candidate': $(Test-Path $candidate)"
    }

    $ports = Get-CimInstance Win32_SerialPort | Select-Object DeviceID, Description, PNPDeviceID
    if ($ports) {
        $ports | ForEach-Object {
            Write-Host "Serial Port: $($_.DeviceID) | $($_.Description) | $($_.PNPDeviceID)"
        }
    } else {
        Write-Host "Serial Ports: None detected"
    }
    Write-Host "PortNames (.NET): $([System.IO.Ports.SerialPort]::GetPortNames() -join ', ')"
}
finally {
    Pop-Location
}
