param([Parameter(Mandatory)][string]$Profile)

$ErrorActionPreference = 'Stop'
$lock = Get-Content (Join-Path $PSScriptRoot 'ci-inputs.json') -Raw | ConvertFrom-Json -AsHashtable
if (-not $lock.ContainsKey($Profile)) {
    throw "Unknown SDK profile $Profile."
}

$staging = Join-Path $env:RUNNER_TEMP 'slate-sdks'
$curl = (Get-Command curl -CommandType Application | Select-Object -First 1).Source
foreach ($asset in $lock[$Profile]) {
    # Install CMeta, Base, then Utils into the same prefix. Utils ships its
    # matching Base and CMeta binaries; their exported paths stay relative.
    $directoryName = if ($asset.env -eq 'CC') { 'CC' } else { 'sdk' }
    $destination = Join-Path $staging $directoryName
    New-Item -Path $destination -ItemType Directory -Force | Out-Null
    $archive = Join-Path $staging ([IO.Path]::GetFileName($asset.url))
    & $curl --fail --location --retry 3 --output $archive $asset.url
    if ($LASTEXITCODE -ne 0) { throw "Download failed for $($asset.url)." }
    if ((Get-FileHash -LiteralPath $archive).Hash -ne $asset.sha256) {
        throw "SHA-256 mismatch for $archive."
    }

    tar -xf $archive -C $destination
    if ($LASTEXITCODE -ne 0) { throw "Could not extract $archive." }

    $markerRel = $asset.marker.Replace('\', '/')
    $markerLeaf = Split-Path $markerRel -Leaf
    $matches = @(Get-ChildItem -LiteralPath $destination -File -Recurse -Filter $markerLeaf | Where-Object {
        $_.FullName.Replace('\', '/').EndsWith("/$markerRel")
    })
    if ($matches.Count -ne 1) {
        throw "Expected one $markerRel in $archive (found $($matches.Count))."
    }
    $markerFull = $matches[0].FullName.Replace('\', '/')
    $rootDir = $markerFull.Substring(0, $markerFull.Length - $markerRel.Length - 1)

    if ($asset.env -eq 'CC') {
        $binDir = Split-Path $markerFull -Parent
        Add-Content -LiteralPath $env:GITHUB_PATH -Value $binDir -Encoding utf8
        Add-Content -LiteralPath $env:GITHUB_ENV -Value "CC=$markerFull" -Encoding utf8
        Add-Content -LiteralPath $env:GITHUB_ENV -Value "LLVM_MINGW_ROOT=$rootDir" -Encoding utf8
    } else {
        Add-Content -LiteralPath $env:GITHUB_ENV -Value "$($asset.env)=$rootDir" -Encoding utf8
    }
}
