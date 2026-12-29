# Flash ONLY the app partition and the storage (littlefs) data partition.
# Bootloader / partition table / NVS / factory assets are NEVER touched.
# Full-factory restore is always possible with
# firmware/ESP32-P4-WIFI6-Touch-LCD-7B_FactoryOnly_20261105.bin @0x0.
param(
    [string]$Port = "COM3",
    # Python that has esptool installed. Defaults to `python` on PATH, which is
    # what the ESP-IDF environment provides.
    [string]$Python = "python",
    [int]$Baud = 460800
)

$ErrorActionPreference = "Stop"
$proj = $PSScriptRoot

# Partition offsets and sizes from partitions.csv: factory app @0x110000,
# storage @0x1000000. Reject oversized images before writing anything so a bad
# build cannot spill into the model/adjacent partitions or past 32 MB flash.
$APP_OFFSET     = "0x110000"
$APP_MAX_SIZE   = 0xD00000
$STORAGE_OFFSET = "0x1000000"
$STORAGE_MAX_SIZE = 0x1000000

$app     = Join-Path $proj "build\system_monitor.bin"
$storage = Join-Path $proj "build\storage.bin"

if (-not (Test-Path $app)) { throw "app image not found: $app (run 'idf.py build' first)" }
$appSize = (Get-Item $app).Length
if ($appSize -le 0 -or $appSize -gt $APP_MAX_SIZE) {
    throw ("app image size {0} is outside 1..{1} bytes for factory @{2}" -f $appSize, $APP_MAX_SIZE, $APP_OFFSET)
}

$storagePresent = Test-Path $storage
if ($storagePresent) {
    $storageSize = (Get-Item $storage).Length
    if ($storageSize -le 0 -or $storageSize -gt $STORAGE_MAX_SIZE) {
        throw ("storage image size {0} is outside 1..{1} bytes for storage @{2}" -f $storageSize, $STORAGE_MAX_SIZE, $STORAGE_OFFSET)
    }
}

$common = @("--chip", "esp32p4", "-p", $Port, "-b", "$Baud",
            "--before", "default-reset", "--after", "hard-reset")

if ($storagePresent) {
    Write-Host "== flashing app @$APP_OFFSET + littlefs storage @$STORAGE_OFFSET on $Port"
    & $Python -m esptool @common write-flash $APP_OFFSET $app $STORAGE_OFFSET $storage
} else {
    Write-Warning "littlefs image not present ($storage); flashing app only @$APP_OFFSET"
    & $Python -m esptool @common write-flash $APP_OFFSET $app
}

if ($LASTEXITCODE -ne 0) { throw "esptool failed with exit code $LASTEXITCODE" }
Write-Host "== done (reset with --after hard-reset)"
