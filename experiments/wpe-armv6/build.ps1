$ErrorActionPreference = 'Stop'
$inputs = (Resolve-Path "$PSScriptRoot\..\..\..\vx-eme").Path
$out = (New-Item -Type Directory -Force "$inputs\out").FullName
$log = Join-Path $out 'docker.log'
"Docker build started $(Get-Date -Format o)" | Set-Content $log
$ErrorActionPreference = 'Continue'
docker version --format '{{.Server.Version}}' 2>&1 | Tee-Object -FilePath $log -Append
if ($LASTEXITCODE) { exit $LASTEXITCODE }
docker run --rm --name vx-wpe-compile --mount "type=volume,src=vx-wpe-2481,dst=/work" --mount "type=bind,src=$PSScriptRoot,dst=/src,readonly" --mount "type=bind,src=$inputs,dst=/inputs,readonly" --mount "type=bind,src=$out,dst=/output" debian:trixie-slim bash -c 'set -o pipefail; bash /src/build.sh 2>&1 | tee /output/build.log' 2>&1 | Tee-Object -FilePath $log -Append
$status = $LASTEXITCODE
"Exit $status" | Add-Content $log
exit $status
