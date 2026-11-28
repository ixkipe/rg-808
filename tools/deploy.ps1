# RG-808 / RG-SMP deploy: scp the port zip + install script to the device (muOS SSH/SFTP).
# Usage: .\tools\deploy.ps1 192.168.1.50 [-Machine 808|smp]
# Enable SSH on muOS first: Configuration > Connectivity > ... (see muos.dev/web/ssh).
param(
  [Parameter(Mandatory=$true)][string]$Ip,
  [string]$User = "root",
  [ValidateSet("808","smp")][string]$Machine = "808",
  [string]$Zip = ""
)
$ErrorActionPreference = 'Stop'
if ($Zip -eq "") { $Zip = if ($Machine -eq "808") { "dist\rg808.zip" } else { "dist\rgsmp.zip" } }
$root = Split-Path -Parent $PSScriptRoot
$zipPath = Join-Path $root $Zip
if (-not (Test-Path $zipPath)) { throw "missing $zipPath - build it first (see tools/portmaster-build)" }
$name = if ($Machine -eq "808") { "rg808" } else { "rgsmp" }
$launch = if ($Machine -eq "808") { "RG808" } else { "RG-SMP" }

"copying $zipPath -> ${User}@${Ip}:/tmp/"
scp -o StrictHostKeyChecking=no $zipPath "${User}@${Ip}:/tmp/$name.zip"
scp -o StrictHostKeyChecking=no "$root\tools\device\install.sh" "${User}@${Ip}:/tmp/install.sh"

"installing on device..."
ssh -o StrictHostKeyChecking=no "${User}@${Ip}" "sh /tmp/install.sh /tmp/$name.zip"

"done. Launch $launch from Explore Content > Ports on the device."
