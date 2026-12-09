<#
.SYNOPSIS
    Build the single-channel portable Windows x64 PhoneShrink release package.
#>
param(
    [string]$Version,
    [string]$OutputDir,
    [switch]$SkipSourceZip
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
$git = (Get-Command git.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source
if (!$git) { throw 'git.exe is required to extract x264 license notice' }

. "$root/scripts/toolchain/msys-env.ps1"
Enter-ProjectMsys
$pfx = "$Msys/ucrt64"
$tar = "$Msys/usr/bin/bsdtar.exe"
$downloads = "$root/.tools/downloads"

if (!$Version) {
    $cmakeText = [IO.File]::ReadAllText("$root/CMakeLists.txt", [Text.UTF8Encoding]::new($false, $true))
    if ($cmakeText -match 'project\(PhoneShrink\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)') { $Version = $Matches[1] }
    else { throw 'Cannot parse project(PhoneShrink VERSION ...) from CMakeLists.txt' }
}

$ffmpegDir = "$root/.tools/ffmpeg-shared"
$heifDir = "$root/.tools/libheif-decoder"
$adbDir = "$root/.tools/bin/adb-official"
$oxipngDir = "$root/.tools/bin/image/oxipng-10.2.1-2"
$phoneHelperNames = @('phoneshrink-replace-aarch64', 'phoneshrink-replace-armv7a', 'phoneshrink-replace-x86_64')
$phoneHelpers = @($phoneHelperNames | ForEach-Object { "$root/.tools/bin/phone/$_" })
$requiredArtifacts = @("$ffmpegDir/bin/ffmpeg.exe", "$ffmpegDir/bin/ffprobe.exe", "$ffmpegDir/bin/ffplay.exe",
                       "$heifDir/bin/libheif.dll", "$adbDir/adb.exe", "$adbDir/AdbWinApi.dll",
                       "$adbDir/AdbWinUsbApi.dll", "$oxipngDir/oxipng.exe") + $phoneHelpers
foreach ($req in $requiredArtifacts) {
    if (!(Test-Path -LiteralPath $req -PathType Leaf)) { throw "Missing required toolchain artifact: $req" }
}

$buildDir = Join-Path $root "build/release-$Version"
$distDir = if ($OutputDir) { $OutputDir } else { Join-Path $root "dist/$Version" }
$stageName = "PhoneShrink-$Version-win-x64"
$stageDir = Join-Path $distDir $stageName
$zipPath = Join-Path $distDir "$stageName.zip"
$scratch = Join-Path $buildDir 'license-scratch'

New-Item -ItemType Directory -Force -Path $distDir | Out-Null
foreach ($p in @($stageDir, $scratch)) { if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force } }
if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
New-Item -ItemType Directory -Force -Path $stageDir, "$stageDir/tools", "$stageDir/platforms", "$stageDir/imageformats", "$stageDir/licenses", $scratch | Out-Null

# 1. Configure & compile Release binaries (portable mode, zero tests)
& cmake -S $root -B $buildDir -G Ninja `
    -DCMAKE_BUILD_TYPE=Release `
    -DPHONESHRINK_PORTABLE_RELEASE=ON `
    -DBUILD_TESTING=OFF `
    "-DPHONESHRINK_FFMPEG_DIR=$ffmpegDir" `
    "-DPHONESHRINK_LIBHEIF_DIR=$heifDir"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed ($LASTEXITCODE)" }

& cmake --build $buildDir --parallel --target PhoneShrink phoneshrink-thumb
if ($LASTEXITCODE -ne 0) { throw "CMake build failed ($LASTEXITCODE)" }

# 2. Stage primary binaries, Qt plugins, and flat tools/ directory
Copy-Item -LiteralPath "$buildDir/PhoneShrink.exe", "$buildDir/phoneshrink-thumb.exe" -Destination $stageDir
& "$pfx/bin/strip.exe" --strip-unneeded "$stageDir/PhoneShrink.exe"
if ($LASTEXITCODE -ne 0) { throw 'strip PhoneShrink.exe failed' }

Copy-Item -LiteralPath "$pfx/share/qt6/plugins/platforms/qwindows.dll" -Destination "$stageDir/platforms"
Copy-Item -LiteralPath "$pfx/share/qt6/plugins/imageformats/qgif.dll", "$pfx/share/qt6/plugins/imageformats/qjpeg.dll" -Destination "$stageDir/imageformats"
[IO.File]::WriteAllText("$stageDir/qt.conf", "[Paths]`r`nPrefix = .`r`nPlugins = .`r`n", [Text.Encoding]::ASCII)

$toolFiles = @("$ffmpegDir/bin/ffmpeg.exe", "$ffmpegDir/bin/ffprobe.exe", "$ffmpegDir/bin/ffplay.exe",
    "$adbDir/adb.exe", "$adbDir/AdbWinApi.dll", "$adbDir/AdbWinUsbApi.dll",
    "$oxipngDir/oxipng.exe") + $phoneHelpers
Copy-Item -LiteralPath $toolFiles -Destination "$stageDir/tools"

# 3. Collect transitive PE DLL closure into root dir (zero cross-directory duplicates)
$dllSearch = @("$heifDir/bin", "$ffmpegDir/bin", "$pfx/bin")
$seenPe = @{}
$imports = [Collections.Generic.List[object]]::new()
$forbiddenRe = 'x265|aom|svtav1|rav1e|openh264|cryptopp|kvazaar|openjp|brotlienc|absl|protobuf'
function Get-Rel([string]$base, [string]$full) {
    $full.Substring($base.TrimEnd('\', '/').Length + 1).Replace('\', '/')
}
function Collect-Pe([string]$pe) {
    if ($seenPe.ContainsKey($pe)) { return }
    $seenPe[$pe] = $true
    $deps = & "$pfx/bin/objdump.exe" -p $pe | ForEach-Object { if ($_ -match 'DLL Name:\s+(\S+)') { $Matches[1] } }
    if ($LASTEXITCODE -ne 0) { throw "objdump failed: $pe" }
    foreach ($dep in $deps) {
        if ($dep -match $forbiddenRe) { throw "Forbidden DLL dependency leaked: $pe -> $dep" }
        $isToolLocal = Test-Path -LiteralPath "$stageDir/tools/$dep"
        $dest = "$stageDir/$dep"
        $src = $null
        if (!$isToolLocal) {
            foreach ($dir in $dllSearch) {
                $cand = Join-Path $dir $dep
                if (Test-Path -LiteralPath $cand -PathType Leaf) { $src = $cand; break }
            }
        }
        if ($src) {
            if (!(Test-Path -LiteralPath $dest -PathType Leaf)) { Copy-Item -LiteralPath $src -Destination $dest }
            Collect-Pe $dest
            $prov = 'package'
        } elseif ($isToolLocal) {
            Collect-Pe "$stageDir/tools/$dep"
            $prov = 'package'
        } elseif ($dep -match '^(api|ext)-ms-win-' -or (Test-Path -LiteralPath "$env:SystemRoot/System32/$dep")) {
            $prov = 'Windows'
        } else {
            throw "Unresolved PE dependency: $pe -> $dep"
        }
        $imports.Add([ordered]@{ file = (Get-Rel $stageDir $pe); import = $dep; provider = $prov })
    }
}
foreach ($entry in @(
    "$stageDir/PhoneShrink.exe", "$stageDir/phoneshrink-thumb.exe",
    "$stageDir/platforms/qwindows.dll", "$stageDir/imageformats/qgif.dll", "$stageDir/imageformats/qjpeg.dll",
    "$stageDir/tools/ffmpeg.exe", "$stageDir/tools/ffprobe.exe", "$stageDir/tools/ffplay.exe",
    "$stageDir/tools/adb.exe", "$stageDir/tools/AdbWinApi.dll", "$stageDir/tools/AdbWinUsbApi.dll",
    "$stageDir/tools/oxipng.exe")) {
    Collect-Pe $entry
}

# 4. Build binary provenance manifest and collect exact license notices
$utf8Strict = [Text.UTF8Encoding]::new($false, $true)
$lock = @(Import-Csv -LiteralPath "$root/third_party/manifests/components.tsv" -Delimiter "`t" -Encoding UTF8)
$byId = @{}
$owners = @{}
foreach ($item in $lock) {
    if ($item.Id -eq 'project') { $item.Version = $Version; $item.Source = "PhoneShrink-$Version/" }
    $byId[$item.Id] = $item
    foreach ($pkg in ($item.Packages -split ';' | Where-Object { $_ })) {
        $db = "$Msys/var/lib/pacman/local/mingw-w64-ucrt-x86_64-$pkg-$($item.Version)/files"
        if (!(Test-Path -LiteralPath $db -PathType Leaf)) { throw "Missing UCRT64 package metadata: $pkg-$($item.Version)" }
        foreach ($line in (Get-Content -LiteralPath $db -Encoding UTF8)) {
            if ($line -match '^ucrt64/.*/([^/]+\.dll)$') { $owners[$Matches[1]] = $item }
        }
    }
}
$direct = @{
    'PhoneShrink.exe' = 'project'; 'phoneshrink-thumb.exe' = 'project'
    'ffmpeg.exe' = 'ffmpeg'; 'ffprobe.exe' = 'ffmpeg'; 'ffplay.exe' = 'ffmpeg'
    'SDL2.dll' = 'SDL2'; 'libheif.dll' = 'libheif'; 'oxipng.exe' = 'oxipng'
    'adb.exe' = 'android-platform-tools'; 'AdbWinApi.dll' = 'android-platform-tools'; 'AdbWinUsbApi.dll' = 'android-platform-tools'
}
$binManifest = Get-ChildItem -LiteralPath $stageDir -Recurse -File | Where-Object { $_.Extension -in '.exe', '.dll' -or $_.Name -in $phoneHelperNames } | Sort-Object FullName | ForEach-Object {
    $comp = if ($_.Name -in $phoneHelperNames) { $byId['project'] }
            elseif ($_.Name -match '^(avcodec|avdevice|avfilter|avformat|avutil|swresample|swscale)-.*\.dll$') { $byId['ffmpeg'] }
            elseif ($direct.ContainsKey($_.Name)) { $byId[$direct[$_.Name]] }
            else { $owners[$_.Name] }
    if (!$comp) { throw "Binary has no provenance in components.tsv: $($_.Name)" }
    [pscustomobject]@{ Path = (Get-Rel $stageDir $_.FullName); Component = $comp.Id; Version = $comp.Version; License = $comp.License; Source = $comp.Source }
}

$legal = "$stageDir/licenses"
$binManifest | Export-Csv -NoTypeInformation -Encoding utf8 -LiteralPath "$legal/binary-manifest.csv"
[IO.File]::WriteAllText("$legal/pe-imports.json", ($imports | ConvertTo-Json -Depth 4), [Text.UTF8Encoding]::new($false))
$compLines = [IO.File]::ReadAllLines("$root/third_party/manifests/components.tsv", $utf8Strict) | ForEach-Object {
    $cols = $_ -split "`t", -1
    if ($cols.Count -ge 6 -and $cols[0] -eq 'project') {
        $cols[2] = $Version
        $cols[4] = "PhoneShrink-$Version/"
        $cols[5] = "PhoneShrink-$Version-corresponding-source.zip (project repository)"
        $cols -join "`t"
    } else {
        $_
    }
}
[IO.File]::WriteAllText("$legal/components.tsv", ($compLines -join "`n") + "`n", [Text.UTF8Encoding]::new($false))

# Installed UCRT64 license directories
foreach ($item in $lock) {
    foreach ($pkg in ($item.Packages -split ';' | Where-Object { $_ })) {
        if ($pkg -in 'icu', 'libx264') { continue }
        $srcLic = "$pfx/share/licenses/$pkg"
        if (!(Test-Path -LiteralPath $srcLic -PathType Container)) { throw "Missing UCRT64 license dir: $srcLic" }
        Copy-Item -LiteralPath $srcLic -Destination $legal -Recurse -Force
    }
}
function Extract-Members([string]$archive, [string]$dest, [string]$pattern) {
    $members = @(& $tar -tf $archive | Where-Object { $_ -match $pattern })
    if ($LASTEXITCODE -ne 0 -or !$members.Count) { throw "Missing pattern '$pattern' in $archive" }
    New-Item -ItemType Directory -Force -Path $dest | Out-Null
    & $tar -xf $archive -C $dest @members
    if ($LASTEXITCODE -ne 0) { throw "Extract failed: $archive" }
}
function Extract-Nested([string]$id, [string]$nestedRe, [string]$noticeRe) {
    $outer = Join-Path $downloads $byId[$id].Source
    $inner = @(& $tar -tf $outer | Where-Object { $_ -match $nestedRe })
    if ($LASTEXITCODE -ne 0 -or $inner.Count -ne 1) { throw "Ambiguous or failed nested archive lookup for $id ($LASTEXITCODE)" }
    & $tar -xf $outer -C $scratch $inner[0]
    if ($LASTEXITCODE -ne 0) { throw "Outer extract failed: $outer" }
    Extract-Members "$scratch/$($inner[0])" "$legal/$id" $noticeRe
}

Extract-Nested 'icu' '/icu4c.*\.tgz$' '^icu/(LICENSE|source/data/(LICENSE|unidata/[^/]*[Ll]icense[^/]*))$'
Extract-Nested 'gettext-runtime' '/gettext-.*\.tar\.lz$' '^[^/]+/gettext-runtime/intl/COPYING\.LIB$'
Extract-Nested 'libiconv' '/libiconv-.*\.tar\.gz$' '^[^/]+/COPYING\.LIB$'
Extract-Nested 'qt6-base' '/qtbase-.*\.tar\.xz$' '^[^/]+/src/.*qt_attribution(s)?\.json$'
Extract-Nested 'rust-runtime' '/rustc-[^/]+-src\.tar\.xz$' '^[^/]+/(COPYRIGHT|LICENSE-(MIT|APACHE)|LICENSES/.+|license-metadata\.json)$'

# x264 COPYING from pinned bare clone in MSYS2 source tarball
$x264Tree = "$scratch/x264-tree"
New-Item -ItemType Directory -Force -Path $x264Tree, "$legal/x264" | Out-Null
& $tar -xf (Join-Path $downloads $byId['x264'].Source) -C $x264Tree
if ($LASTEXITCODE -ne 0) { throw "Extract x264 source tarball failed ($LASTEXITCODE)" }
$x264Pkgbuild = [IO.File]::ReadAllText("$x264Tree/mingw-w64-x264/PKGBUILD", $utf8Strict)
$x264Commit = [regex]::Match($x264Pkgbuild, '(?m)^_(?:commit|gitcommit)=["'']?([0-9a-f]{7,40})').Groups[1].Value
if (!$x264Commit) { throw 'Cannot parse x264 commit from PKGBUILD' }
$x264CopyLines = @(& $git "--git-dir=$x264Tree/mingw-w64-x264/x264" show "${x264Commit}:COPYING")
if ($LASTEXITCODE -ne 0 -or !$x264CopyLines.Count) { throw "Failed to extract x264 COPYING for commit $x264Commit ($LASTEXITCODE)" }
$x264Copy = $x264CopyLines -join "`n"
if ([string]::IsNullOrWhiteSpace($x264Copy)) { throw 'Extracted x264 COPYING is empty' }
[IO.File]::WriteAllText("$legal/x264/COPYING", "$x264Copy`n", [Text.UTF8Encoding]::new($false))

# Custom-built & official standalone notices
Extract-Members "$downloads/ffmpeg-9.1.tar.xz" "$legal/ffmpeg" '^[^/]+/(COPYING\.[^/]+|LICENSE\.md)$'
Extract-Members "$downloads/nv-codec-headers-n12.2.72.0.tar.gz" "$legal/nv-codec-headers" '^[^/]+/include/ffnvcodec/[^/]+\.h$'
New-Item -ItemType Directory -Force -Path "$legal/libheif", "$legal/amf", "$legal/libvpl", "$legal/SDL2", "$legal/android-platform-tools", "$legal/android-helper", "$legal/oxipng", "$legal/lucide-icons", "$legal/fonts-inter" | Out-Null
Copy-Item -LiteralPath "$heifDir/COPYING" -Destination "$legal/libheif/COPYING"
Copy-Item -LiteralPath "$root/.tools/src/AMF-1.5.3/LICENSE.txt" -Destination "$legal/amf/LICENSE.txt"
$vplLicDir = if (Test-Path -LiteralPath "$ffmpegDir/libvpl-licenses/license.txt" -PathType Leaf) {
    "$ffmpegDir/libvpl-licenses"
} else {
    "$root/build/ffmpeg-shared/vpl-prefix/share/vpl/licensing"
}
Copy-Item -LiteralPath "$vplLicDir/license.txt", "$vplLicDir/third-party-programs.txt" -Destination "$legal/libvpl"
Copy-Item -LiteralPath "$ffmpegDir/SDL2-LICENSE.txt" -Destination "$legal/SDL2/LICENSE.txt"
Copy-Item -LiteralPath "$adbDir/NOTICE.txt" -Destination "$legal/android-platform-tools/NOTICE.txt"
Copy-Item -LiteralPath "$root/.tools/zig-x86_64-windows-0.15.2/lib/libc/musl/COPYRIGHT" -Destination "$legal/android-helper/musl-COPYRIGHT.txt"
Copy-Item -LiteralPath "$root/.tools/zig-x86_64-windows-0.15.2/LICENSE" -Destination "$legal/android-helper/zig-LICENSE.txt"
Copy-Item -LiteralPath "$root/third_party/lucide-icons/LICENSE", "$root/third_party/lucide-icons/PROVENANCE.json" -Destination "$legal/lucide-icons"
Copy-Item -LiteralPath "$root/third_party/fonts-inter/OFL.txt", "$root/third_party/fonts-inter/PROVENANCE.json" -Destination "$legal/fonts-inter"

# Oxipng + Rust crate notices
Copy-Item -LiteralPath "$oxipngDir/.PKGINFO", "$oxipngDir/.BUILDINFO", "$oxipngDir/LICENSE", "$root/third_party/manifests/oxipng-windows-crates.tsv" -Destination "$legal/oxipng"
Extract-Nested 'oxipng' '/oxipng-[^/]+\.tar\.gz$' '^[^/]+/Cargo\.lock$'
$cargoLock = @(Get-ChildItem -LiteralPath "$legal/oxipng" -Filter 'Cargo.lock' -Recurse -File)[0].FullName
& "$pfx/bin/python.exe" "$PSScriptRoot/oxipng-notices.py" $cargoLock "$root/third_party/manifests/oxipng-windows-crates.tsv" "$downloads/stage4-I05/oxipng-crates" "$legal/oxipng" "$scratch/oxipng-crates"
if ($LASTEXITCODE -ne 0) { throw 'oxipng-notices.py failed' }

# 5. Top-level documentation & clean notice template
Copy-Item -LiteralPath "$root/LICENSE", "$root/LICENSE_SCOPE.md", "$root/README.md" -Destination $stageDir
$noticeText = [IO.File]::ReadAllText("$root/third_party/notices/THIRD_PARTY_NOTICES.md", $utf8Strict).Replace('{{VERSION}}', $Version)
[IO.File]::WriteAllText("$stageDir/THIRD_PARTY_NOTICES.md", $noticeText, [Text.UTF8Encoding]::new($false))

# 6. Create portable ZIP (standard POSIX '/' entry separators)
Compress-PosixZip $stageDir $zipPath
$unpacked = (Get-ChildItem -LiteralPath $stageDir -Recurse -File | Measure-Object Length -Sum).Sum
$zipItem = Get-Item -LiteralPath $zipPath
Write-Host ("Built {0}: {1:N2} MiB zipped ({2:N2} MiB unpacked)" -f $zipItem.Name, ($zipItem.Length / 1MB), ($unpacked / 1MB))

if (!$SkipSourceZip) {
    & "$PSScriptRoot/package-sources.ps1" -Version $Version -OutputDir $distDir -OxipngCratesManifest "$scratch/oxipng-crates/sources.tsv" -OxipngCargoLock "$scratch/oxipng-crates/Cargo.lock"
}
$zipItem | Select-Object FullName, Length
