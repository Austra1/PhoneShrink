<#
.SYNOPSIS
    Package the PhoneShrink corresponding-source archive (clean repo + custom-built upstream sources + SHA-256 source lock).
#>
param(
    [string]$Version,
    [string]$OutputDir,
    [string]$OxipngCratesManifest,
    [string]$OxipngCargoLock
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = (Resolve-Path "$PSScriptRoot/../..").Path

function Compress-PosixZip([string]$SourceDir, [string]$ZipPath) {
    $srcFull = (Resolve-Path -LiteralPath $SourceDir).Path.TrimEnd('\', '/')
    $baseName = Split-Path -Leaf $srcFull
    if (Test-Path -LiteralPath $ZipPath) { Remove-Item -LiteralPath $ZipPath -Force }
    $zip = [IO.Compression.ZipFile]::Open($ZipPath, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($f in (Get-ChildItem -LiteralPath $srcFull -Recurse -File -Force | Sort-Object FullName)) {
            $rel = $f.FullName.Substring($srcFull.Length + 1).Replace('\', '/')
            $entry = $zip.CreateEntry("$baseName/$rel", [IO.Compression.CompressionLevel]::Optimal)
            $entry.LastWriteTime = [DateTimeOffset]$f.LastWriteTimeUtc
            $inStream = [IO.File]::OpenRead($f.FullName)
            try {
                $outStream = $entry.Open()
                try { $inStream.CopyTo($outStream) } finally { $outStream.Dispose() }
            } finally { $inStream.Dispose() }
        }
    } finally { $zip.Dispose() }
}
$downloads = "$root/.tools/downloads"
$tar = "$root/.tools/msys64/usr/bin/bsdtar.exe"

$utf8Strict = [Text.UTF8Encoding]::new($false, $true)
if (!$Version) {
    $cmakeText = [IO.File]::ReadAllText("$root/CMakeLists.txt", $utf8Strict)
    if ($cmakeText -match 'project\(PhoneShrink\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { $Version = $Matches[1] }
    else { throw 'Cannot parse project(PhoneShrink VERSION ...) from CMakeLists.txt' }
}

$distDir = if ($OutputDir) { $OutputDir } else { Join-Path $root "dist/$Version" }
$stageName = "PhoneShrink-$Version-corresponding-source"
$stageDir = Join-Path $distDir $stageName
$projDir = Join-Path $stageDir "PhoneShrink-$Version"
$zipPath = Join-Path $distDir "$stageName.zip"

New-Item -ItemType Directory -Force -Path $distDir | Out-Null
if (Test-Path -LiteralPath $stageDir) { Remove-Item -LiteralPath $stageDir -Recurse -Force }
if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
New-Item -ItemType Directory -Force -Path $projDir, "$projDir/docs", "$projDir/third_party", "$stageDir/build-config/ffmpeg-shared", "$stageDir/oxipng-crates" | Out-Null

# 1. Clean repository whitelist snapshot
foreach ($f in @('CMakeLists.txt', 'LICENSE', 'LICENSE_SCOPE.md', 'README.md', '.gitignore')) {
    Copy-Item -LiteralPath (Join-Path $root $f) -Destination $projDir
}
foreach ($f in @('BUILDING.md')) {
    Copy-Item -LiteralPath (Join-Path $root "docs/$f") -Destination "$projDir/docs"
}
foreach ($d in @('src', 'tests', 'scripts')) {
    Copy-Item -LiteralPath (Join-Path $root $d) -Destination $projDir -Recurse
}
foreach ($d in @('notices', 'manifests', 'lucide-icons', 'fonts-inter')) {
    Copy-Item -LiteralPath (Join-Path $root "third_party/$d") -Destination "$projDir/third_party" -Recurse
}

# 2. Embed upstream sources & sanitized build configs for custom-built and compact GPL/LGPL components
$embeddedArchives = @(
    'ffmpeg-9.1.tar.xz',
    'ffmpeg-9.1.tar.xz.asc',
    'libvpl-2.17.0.tar.gz',
    'AMF-1.5.3-headers.tar.gz',
    'nv-codec-headers-n12.2.72.0.tar.gz',
    'mingw-w64-libheif-1.23.7-2.src.tar.zst',
    'mingw-w64-x264-0.165.r3222.b35605a-3.src.tar.zst',
    'mingw-w64-jbigkit-2.1-6.src.tar.zst',
    'mingw-w64-libde265-1.1.3-1.src.tar.zst',
    'mingw-w64-libraw-0.22.3-1.src.tar.zst'
)
foreach ($name in $embeddedArchives) {
    $srcFile = Join-Path $downloads $name
    if (!(Test-Path -LiteralPath $srcFile -PathType Leaf)) { throw "Missing embedded upstream source: $srcFile" }
    Copy-Item -LiteralPath $srcFile -Destination $stageDir
}

$ffCfgDir = "$root/.tools/ffmpeg-shared/build-config"
foreach ($cfg in @('config.h', 'config_components.h', 'config.mak')) {
    $p = Join-Path $ffCfgDir $cfg
    if (!(Test-Path -LiteralPath $p -PathType Leaf)) { throw "Missing sanitized FFmpeg build config: $p" }
    Copy-Item -LiteralPath $p -Destination "$stageDir/build-config/ffmpeg-shared/$cfg"
}

$oxipngDir = "$root/.tools/bin/image/oxipng-10.2.1-2"
Copy-Item -LiteralPath "$oxipngDir/.PKGINFO" -Destination "$stageDir/oxipng-PKGINFO.txt"
Copy-Item -LiteralPath "$oxipngDir/.BUILDINFO" -Destination "$stageDir/oxipng-BUILDINFO.txt"

# Ensure oxipng crate manifest exists even when package-sources.ps1 is invoked standalone
if (!$OxipngCratesManifest -or !(Test-Path -LiteralPath $OxipngCratesManifest)) {
    $tmpOxi = Join-Path $root ".work/tmp/pkg-src-oxipng"
    if (Test-Path -LiteralPath $tmpOxi) { Remove-Item -LiteralPath $tmpOxi -Recurse -Force }
    New-Item -ItemType Directory -Force -Path $tmpOxi | Out-Null
    $outer = "$downloads/mingw-w64-oxipng-10.2.1-2.src.tar.zst"
    $inner = @(& $tar -tf $outer | Where-Object { $_ -match '/oxipng-[^/]+\.tar\.gz$' })[0]
    if ($LASTEXITCODE -ne 0 -or !$inner) { throw "Failed to locate nested oxipng archive in $outer ($LASTEXITCODE)" }
    & $tar -xf $outer -C $tmpOxi $inner
    if ($LASTEXITCODE -ne 0) { throw "Failed to extract nested oxipng archive ($LASTEXITCODE)" }
    $lockMember = @(& $tar -tf "$tmpOxi/$inner" | Where-Object { $_ -match '^[^/]+/Cargo\.lock$' })[0]
    if ($LASTEXITCODE -ne 0 -or !$lockMember) { throw "Failed to locate Cargo.lock in $inner ($LASTEXITCODE)" }
    & $tar -xf "$tmpOxi/$inner" -C $tmpOxi $lockMember
    if ($LASTEXITCODE -ne 0) { throw "Failed to extract Cargo.lock ($LASTEXITCODE)" }
    $cargoLockFile = (Get-ChildItem -LiteralPath $tmpOxi -Filter 'Cargo.lock' -Recurse -File)[0].FullName
    & "$root/.tools/msys64/ucrt64/bin/python.exe" "$PSScriptRoot/oxipng-notices.py" $cargoLockFile "$root/third_party/manifests/oxipng-windows-crates.tsv" "$downloads/stage4-I05/oxipng-crates" "$tmpOxi/legal" "$tmpOxi/out"
    if ($LASTEXITCODE -ne 0) { throw 'oxipng-notices.py failed in standalone source packaging' }
    $OxipngCratesManifest = "$tmpOxi/out/sources.tsv"
    $OxipngCargoLock = "$tmpOxi/out/Cargo.lock"
}
Copy-Item -LiteralPath $OxipngCratesManifest -Destination "$stageDir/oxipng-crates/sources.tsv"
Copy-Item -LiteralPath $OxipngCargoLock -Destination "$stageDir/oxipng-crates/Cargo.lock"

# 3. Build SHA-256 locked external third-party source manifest (excludes dropped encoders & embedded archives)
$msysLocks = @{}
foreach ($pin in Import-Csv -LiteralPath "$root/third_party/manifests/msys2-source-lock.tsv" -Delimiter "`t" -Encoding UTF8) {
    $msysLocks[$pin.File] = $pin
}
$components = Import-Csv -LiteralPath "$root/third_party/manifests/components.tsv" -Delimiter "`t" -Encoding UTF8
$external = [Collections.Generic.List[object]]::new()
foreach ($row in $components) {
    if ($row.Source -notmatch '^[A-Za-z0-9._+-]+\.src\.tar\.zst$') { continue }
    if ($row.Source -cin $embeddedArchives) { continue }
    $pin = $msysLocks[$row.Source]
    if (!$pin -or $pin.SHA256 -cnotmatch '^[0-9a-f]{64}$') { throw "Missing verified MSYS2 source lock: $($row.Source)" }
    $localFile = Get-Item -LiteralPath (Join-Path $downloads $row.Source)
    if ((Get-FileHash -LiteralPath $localFile.FullName -Algorithm SHA256).Hash -ine $pin.SHA256) {
        throw "Local source archive SHA-256 mismatch: $($row.Source)"
    }
    $external.Add([pscustomobject]@{
        File   = $row.Source
        Origin = "https://repo.msys2.org/mingw/sources/$($row.Source)"
        Bytes  = $localFile.Length
        SHA256 = $pin.SHA256
        Basis  = "MSYS2 OpenPGP $($pin.Signer)"
    })
}
foreach ($c in Import-Csv -LiteralPath $OxipngCratesManifest -Delimiter "`t" -Encoding UTF8) {
    $crateFile = "$($c.Crate)-$($c.Version).crate"
    $localCrate = Get-Item -LiteralPath "$downloads/stage4-I05/oxipng-crates/$crateFile"
    $sha = $c.'Cargo.lock SHA256'
    if ((Get-FileHash -LiteralPath $localCrate.FullName -Algorithm SHA256).Hash -ine $sha) {
        throw "Crate SHA-256 mismatch: $crateFile"
    }
    $external.Add([pscustomobject]@{
        File   = "oxipng-crates/$crateFile"
        Origin = $c.Origin
        Bytes  = $localCrate.Length
        SHA256 = $sha
        Basis  = 'Oxipng Cargo.lock'
    })
}

$tsvLines = @("File`tOrigin`tBytes`tSHA256`tBasis")
foreach ($e in ($external | Sort-Object File)) {
    $tsvLines += ("{0}`t{1}`t{2}`t{3}`t{4}" -f $e.File, $e.Origin, $e.Bytes, $e.SHA256, $e.Basis)
}
[IO.File]::WriteAllText("$stageDir/third-party-sources.tsv", ($tsvLines -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
Copy-Item -LiteralPath "$PSScriptRoot/online-source/fetch-third-party-sources.ps1",
    "$PSScriptRoot/online-source/source-integrity.ps1" -Destination $stageDir
$srcReadme = [IO.File]::ReadAllText("$PSScriptRoot/online-source/README.md", $utf8Strict) -replace 'PhoneShrink-[0-9]+\.[0-9]+\.[0-9]+/docs/BUILDING\.md', "PhoneShrink-$Version/docs/BUILDING.md"
[IO.File]::WriteAllText("$stageDir/README.md", $srcReadme, [Text.UTF8Encoding]::new($false))

# 4. Guard against forbidden runtime/private files or leaked host paths
$finishedDirName = -join [char[]]@(0x6210, 0x54C1)
$badFiles = @(Get-ChildItem -LiteralPath $projDir -Recurse -Force | Where-Object {
    $rel = $_.FullName.Substring($projDir.Length + 1).Replace('\', '/')
    $rel -match ('(^|/)(\.git|\.work[^/]*|\.tools|build|dist|GitHub|__pycache__|final-fix-[^/]*|hotfix-[^/]*|refactor-B|' + $finishedDirName + ')(/|$)') -or
    $rel -match '(^|/)(adbkey[^/]*|queue\.sqlite[^/]*|private-.*|CMakeCache\.txt|desktop-settings\.json|[^/]*\.pyc)$'
})
if ($badFiles.Count) { throw "Forbidden files in source snapshot: $($badFiles[0].FullName)" }

$rootLeaf = Split-Path -Leaf $root
$hostGuards = @([regex]::Escape($rootLeaf))
if ($env:USERNAME) { $hostGuards += [regex]::Escape($env:USERNAME) }
if ($env:USERPROFILE) {
    $hostGuards += [regex]::Escape($env:USERPROFILE)
    $hostGuards += [regex]::Escape($env:USERPROFILE.Replace('\', '/'))
}
$hostPathHits = @(Get-ChildItem -LiteralPath "$stageDir/build-config" -Recurse -File | Select-String -Pattern ($hostGuards -join '|'))
if ($hostPathHits.Count) { throw "Leaked host path in build-config: $($hostPathHits[0].Path):$($hostPathHits[0].LineNumber)" }

Compress-PosixZip $stageDir $zipPath
$zipItem = Get-Item -LiteralPath $zipPath
Write-Host ("Built {0}: {1:N2} MiB ({2} locked external archives)" -f $zipItem.Name, ($zipItem.Length / 1MB), $external.Count)
$zipItem | Select-Object FullName, Length
