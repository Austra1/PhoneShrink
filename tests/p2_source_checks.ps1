#requires -Version 7
param(
    [Parameter(Mandatory)][string]$Scratch,
    [string]$SourceZip
)
$ErrorActionPreference = 'Stop'
$root = (New-Item -ItemType Directory -Path $Scratch).FullName
. "$PSScriptRoot/../scripts/release/online-source/source-integrity.ps1"
function Assert($Condition,[string]$Message) {
    if (!$Condition) { throw $Message }
    "PASS $Message"
}
function Reject([scriptblock]$Step,[string]$Message) {
    $failed = $false
    try { & $Step } catch { $failed = $_.Exception.Message -like "*$Message*" }
    Assert $failed $Message
}
New-Item -ItemType Directory -Path "$root/oxipng-crates" | Out-Null
$expected = 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad'
$fixtures = @(
    @{File='mock-1.src.tar.zst';Origin='https://repo.msys2.org/mingw/sources/mock-1.src.tar.zst';Bytes='3';SHA256=$expected},
    @{File='oxipng-crates/mock-1.crate';Origin='https://static.crates.io/crates/mock/mock-1.crate';Bytes='3';SHA256=$expected}
)
foreach ($row in $fixtures) {
    $file = Join-Path $root $row.File
    [IO.File]::WriteAllText($file,'abc')
    Get-LockedSourceArchive $root $row { throw 'valid cached archive was fetched' }
    Assert ([IO.File]::ReadAllText($file) -ceq 'abc') "valid cached $($row.File)"
    [IO.File]::WriteAllText($file,'xyz')
    Reject { Get-LockedSourceArchive $root $row { throw 'existing archive was replaced' } } 'Existing file failed verification'
    Assert ([IO.File]::ReadAllText($file) -ceq 'xyz') "same-size bad cache retained $($row.File)"
    [IO.File]::Delete($file)
    Reject { Get-LockedSourceArchive $root $row { param($url,$path) [IO.File]::WriteAllText($path,'xyz') } } 'Downloaded file failed verification'
    Assert (!(Test-Path -LiteralPath $file) -and
        !(Get-ChildItem -LiteralPath (Split-Path -Parent $file) -Filter '*.download')) "same-size bad download unpublished $($row.File)"
    Get-LockedSourceArchive $root $row { param($url,$path) [IO.File]::WriteAllText($path,'abc') }
    Assert ([IO.File]::ReadAllText($file) -ceq 'abc') "correct download published $($row.File)"
    $noPin = $row.Clone(); $noPin.SHA256 = ''
    Reject { Get-LockedSourceArchive $root $noPin { throw 'unlocked download' } } 'Missing trusted source size or SHA-256'
}
if ($SourceZip) {
    $unpacked = "$root/unpacked"
    Expand-Archive -LiteralPath $SourceZip -DestinationPath $unpacked
    $outer = @(Get-ChildItem -LiteralPath $unpacked -Directory)[0].FullName
    $manifest = @(Import-Csv -LiteralPath "$outer/第三方源码下载.tsv" -Delimiter "`t")
    Assert ($manifest.Count -gt 31 -and !(($manifest.SHA256 | Where-Object { $_ -cnotmatch '^[0-9a-f]{64}$' }))) "all $($manifest.Count) actual ZIP entries have a SHA-256"
    $ids = @('mingw-w64-zlib-1.4-2.src.tar.zst','oxipng-crates/adler2-2.0.1.crate')
    & "$outer/获取第三方源码.ps1" -Only $ids
    foreach ($name in $ids) {
        $row = $manifest | Where-Object File -CEQ $name
        Assert (Test-LockedSourceArchive (Join-Path $outer $name) ([long]$row.Bytes) $row.SHA256) "actual locked download $name"
    }
    & "$outer/获取第三方源码.ps1" -Only $ids
    Assert (@(Get-ChildItem -LiteralPath $outer -Recurse -File | Where-Object Name -Match '\.(crate|src\.tar\.zst)$').Count -eq 2) "Only fetched two archives"
}
