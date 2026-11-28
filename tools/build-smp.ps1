# Build the RG-SMP PortMaster port zip via the Docker cross-compiler.
#   .\tools\build-smp.ps1   -> dist\rgsmp.zip
# Builds the toolchain image once if it is missing, then runs the cross-build.
param(
  [string]$Image = "rg808build"
)
$ErrorActionPreference = 'Stop'
Set-Location (Split-Path -Parent $PSScriptRoot)

# probes: docker writes to stderr when something is absent - don't let that kill us
$ErrorActionPreference = 'Continue'
docker info *> $null
$dockerOk = ($LASTEXITCODE -eq 0)
docker image inspect $Image *> $null
$imageMissing = ($LASTEXITCODE -ne 0)
$ErrorActionPreference = 'Stop'
if (-not $dockerOk) { throw "Docker is not running - start Docker Desktop first." }

if ($imageMissing) {
  "building toolchain image $Image (one-time)..."
  docker build -t $Image tools/portmaster-build
  if ($LASTEXITCODE -ne 0) { throw "docker build failed" }
}

docker run --rm -e MACHINE=smp -v "${PWD}:/src" $Image
if ($LASTEXITCODE -ne 0) { throw "cross-build failed" }

$zip = "dist\rgsmp.zip"
if (-not (Test-Path $zip)) { throw "cross-build finished but $zip is missing" }
"done: $zip ($([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
exit 0
