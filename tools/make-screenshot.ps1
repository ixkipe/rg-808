# Render a UI screenshot for the port packaging: tools\make-screenshot.ps1 [-Machine 808|smp]
param(
  [ValidateSet("808","smp")][string]$Machine = "808"
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)
$machine = if ($Machine -eq "808") { "808" } else { "smp" }
$port = if ($Machine -eq "808") { "rg808" } else { "rgsmp" }
cmake -S . -B build -DRG_MACHINE=$machine | Out-Null
cmake --build build | Out-Null
if (-not (Test-Path (Get-ChildItem build\assets\wav -Recurse -Filter *.wav | Select-Object -First 1))) {
  cmake -E copy_directory assets build/assets
}
$env:RG808_CONF = 'build\shot-conf'
if (Test-Path build\shot-conf) { Remove-Item -Recurse -Force build\shot-conf }
New-Item -ItemType Directory -Force build\shot-conf | Out-Null
& build\rg808.exe --screenshot "port\$port\screenshot.bmp" | Out-Null
Remove-Item Env:\RG808_CONF
Remove-Item -Recurse -Force build\shot-conf
Add-Type -AssemblyName System.Drawing
$img = [System.Drawing.Image]::FromFile("port\$port\screenshot.bmp")
$img.Save("port\$port\screenshot.png", [System.Drawing.Imaging.ImageFormat]::Png)
$img.Dispose()
Remove-Item "port\$port\screenshot.bmp"
'screenshot updated'
