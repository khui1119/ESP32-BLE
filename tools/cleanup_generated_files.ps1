$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$obsolete = @("build", "build_v100", "build_v100_cdrive", "build_v110")
foreach ($name in $obsolete) {
    $target = Join-Path $root $name
    if (Test-Path -LiteralPath $target) {
        Remove-Item -LiteralPath $target -Recurse -Force
        Write-Host "Removed: $target"
    }
}
foreach ($name in @("test_toolchain_3.o", "toolchain_probe.c", "toolchain_probe.o")) {
    $target = Join-Path $root $name
    if (Test-Path -LiteralPath $target) {
        Remove-Item -LiteralPath $target -Force
        Write-Host "Removed: $target"
    }
}
