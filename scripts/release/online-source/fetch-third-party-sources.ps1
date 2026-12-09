param([string[]]$Only)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/source-integrity.ps1"
$manifest = Join-Path $PSScriptRoot 'third-party-sources.tsv'
$rows = @(Import-Csv -LiteralPath $manifest -Delimiter "`t")
if ($Only) {
    foreach ($id in $Only) {
        if ($id -cnotin $rows.File) { throw "Not a listed source archive: $id" }
    }
    $rows = @($rows | Where-Object { $_.File -cin $Only })
}
if (!$rows) { throw 'The source manifest is empty' }
foreach ($row in $rows) {
    Get-LockedSourceArchive $PSScriptRoot $row {
        param($url, $partial)
        Write-Host "Downloading $($row.File)"
        & "$env:SystemRoot/System32/curl.exe" --proto '=https' --proto-redir '=https' `
            --fail --location --silent --show-error --retry 2 --output $partial -- $url
        if ($LASTEXITCODE -ne 0) {
            throw "Cannot download $url. Check the GitHub Release page for a mirror."
        }
    }
}
