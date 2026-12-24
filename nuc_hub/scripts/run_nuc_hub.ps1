param(
    [int]$Port = 8080,
    [string]$AtomPort = "auto",
    [switch]$EnableFunnel
)

$ErrorActionPreference = "Stop"
$HubDir = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Push-Location $HubDir

try {
    $VenvPy = Join-Path $HubDir ".venv\Scripts\python.exe"
    if (-not (Test-Path $VenvPy)) {
        Write-Host "Creating Python virtual environment..."
        py -m venv .venv
    }
    & $VenvPy -m pip install -q -r requirements.txt

    if ($EnableFunnel) {
        Write-Host "Enabling Tailscale Funnel on port $Port..."
        tailscale funnel --bg $Port
        tailscale funnel status
    }

    $env:DOOR_HUB_HOST = "0.0.0.0"
    $env:DOOR_HUB_PORT = "$Port"
    $env:ATOM_PORT = $AtomPort

    Write-Host "Starting ACLAB NUC Door Hub on http://0.0.0.0:$Port (ATOM_PORT=$AtomPort)..."
    & $VenvPy -m uvicorn app:app --host 0.0.0.0 --port $Port
}
finally {
    Pop-Location
}
