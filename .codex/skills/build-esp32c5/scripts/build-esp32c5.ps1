# Flashes the built air_firmware_esp32c5 over USB. Building and packaging need no script: see ../SKILL.md.
param
(
    [string]$Port
)

$ErrorActionPreference = "Stop"

$RepositoryRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..\..")).Path
$BuildDirectory = Join-Path $RepositoryRoot "air_firmware_esp32c5\.pio\build\esp32c5"
# core_dir in air_firmware_esp32c5\platformio.ini; the first build creates it.
$PlatformIoPython = Join-Path $env:USERPROFILE ".platformio-c5\penv\Scripts\python.exe"

function Get-UploadPort
{
    if ($Port)
    {
        $present = Get-CimInstance Win32_SerialPort | Where-Object { $_.DeviceID -eq $Port }
        if (-not $present)
        {
            throw "Requested port '$Port' is not presently enumerated."
        }
        return $Port
    }

    $ports = @(
        Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
            Where-Object { $_.InstanceId -match "VID_303A" -and $_.FriendlyName -match "\((COM\d+)\)" } |
            ForEach-Object { ([Regex]::Match($_.FriendlyName, "\((COM\d+)\)")).Groups[1].Value }
    )

    if ($ports.Count -eq 0)
    {
        throw "No present Espressif USB port was found. Put the C5 in download mode (hold BOOT, tap RESET, release BOOT)."
    }
    if ($ports.Count -gt 1)
    {
        throw "Multiple Espressif ports are present ($($ports -join ', ')); rerun with -Port COMx."
    }
    return $ports[0]
}

$flashImages = @("bootloader.bin", "partitions.bin", "ota_data_initial.bin", "firmware.bin") |
    ForEach-Object { Join-Path $BuildDirectory $_ }
foreach ($requiredPath in @($PlatformIoPython) + $flashImages)
{
    if (-not (Test-Path -LiteralPath $requiredPath))
    {
        throw "Build firmware first; missing '$requiredPath'."
    }
}

$uploadPort = Get-UploadPort
Write-Output "Uploading ESP32-C5 on $uploadPort."

# The user has already forced ROM download mode. Do not let PlatformIO's default-reset
# sequence disturb that state, and force UTF-8 so esptool's progress bar works on CP1251.
$env:PYTHONUTF8 = "1"
$env:PYTHONIOENCODING = "utf-8"

& $PlatformIoPython -m esptool `
    --chip esp32c5 `
    --port $uploadPort `
    --baud 460800 `
    --before no-reset `
    --after hard-reset `
    write-flash `
    -z `
    --flash-mode dio `
    --flash-freq 80m `
    --flash-size detect `
    0x2000 $flashImages[0] `
    0x8000 $flashImages[1] `
    0xe000 $flashImages[2] `
    0x10000 $flashImages[3]
if ($LASTEXITCODE -ne 0)
{
    exit $LASTEXITCODE
}

Start-Sleep -Seconds 3
$portStillPresent = Get-CimInstance Win32_SerialPort -ErrorAction SilentlyContinue |
    Where-Object { $_.DeviceID -eq $uploadPort }
if (-not $portStillPresent)
{
    Write-Output "$uploadPort disappeared after reset; the application took ownership of the USB pins."
    exit 0
}

# A hard reset can leave ESP32-C5 in DOWNLOAD(UART0/USB). The watchdog reset must be
# requested from the ROM loader without a flasher stub or it has no effect.
Write-Output "$uploadPort remains in the ROM loader; requesting the C5 watchdog reset."
& $PlatformIoPython -m esptool `
    --chip esp32c5 `
    --port $uploadPort `
    --no-stub `
    --before no-reset `
    --after watchdog-reset `
    chip-id
if ($LASTEXITCODE -ne 0)
{
    exit $LASTEXITCODE
}

Start-Sleep -Seconds 3
$portStillPresent = Get-CimInstance Win32_SerialPort -ErrorAction SilentlyContinue |
    Where-Object { $_.DeviceID -eq $uploadPort }
if ($portStillPresent)
{
    throw "$uploadPort remained present after the watchdog reset; application startup is not verified."
}

Write-Output "$uploadPort disappeared after the watchdog reset; application startup is verified."
