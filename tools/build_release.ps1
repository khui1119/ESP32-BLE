param(
    [string]$Version = "ESP32_BLE_1.0.9",
    [string]$BuildDirectory = "build",
    [switch]$BuildFlasher
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$release = Join-Path $root "release\$Version"
$buildRoot = Join-Path $root $BuildDirectory
$packageRoot = Join-Path $buildRoot "release_package"

if (-not (Test-Path (Join-Path $buildRoot "esp32_ble_performance.bin"))) {
    throw "Firmware build output is missing. Build the ESP-IDF project first."
}
New-Item -ItemType Directory -Force -Path $release, $packageRoot | Out-Null
Copy-Item (Join-Path $buildRoot "bootloader\bootloader.bin") (Join-Path $packageRoot "bootloader.bin") -Force
Copy-Item (Join-Path $buildRoot "partition_table\partition-table.bin") (Join-Path $packageRoot "partition-table.bin") -Force
Copy-Item (Join-Path $buildRoot "esp32_ble_performance.bin") (Join-Path $packageRoot "esp32_ble_performance.bin") -Force
@{
    name = "ESP32 BLE Performance Firmware"
    version = $Version
    chip = "esp32s3"
    flashSettings = @{ mode = "dio"; frequency = "80m"; size = "16MB" }
    flashFiles = @(
        @{ address = "0x0"; path = "bootloader.bin" },
        @{ address = "0x8000"; path = "partition-table.bin" },
        @{ address = "0x10000"; path = "esp32_ble_performance.bin" }
    )
} | ConvertTo-Json -Depth 4 | ForEach-Object {
    [System.IO.File]::WriteAllText(
        (Join-Path $packageRoot "manifest.json"),
        $_,
        [System.Text.UTF8Encoding]::new($false)
    )
}
Compress-Archive -Path (Join-Path $packageRoot "*") -DestinationPath (Join-Path $release "$Version.zip") -Force

if ($BuildFlasher) {
    $flasherRelease = Join-Path $root "release\ESP32_Flasher"
    # Build the Chinese display name from Unicode code points so Windows
    # PowerShell 5 does not mojibake a UTF-8 script without a BOM.
    $flasherName = -join @(69, 83, 80, 51, 50, 0x56FA, 0x4EF6, 0x70E7, 0x5F55, 0x5DE5, 0x5177 | ForEach-Object { [char]$_ })
    New-Item -ItemType Directory -Force -Path $flasherRelease | Out-Null
    python -m PyInstaller --noconfirm --clean --onefile --noconsole --name $flasherName --collect-all esptool --collect-all serial --distpath $flasherRelease --workpath (Join-Path $buildRoot "flasher_pyinstaller") --specpath (Join-Path $buildRoot "flasher_spec") (Join-Path $root "tools\firmware_flasher.py")
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    $usageGuide = Get-ChildItem (Join-Path $root "tools") -File -Filter "*.txt" | Select-Object -First 1
    if (-not $usageGuide) { throw "Firmware flasher usage guide was not found." }
    Copy-Item $usageGuide.FullName $flasherRelease -Force
}
Write-Host "Release built: $release"
