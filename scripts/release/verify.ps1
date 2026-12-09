<#
.SYNOPSIS
    Verify an unpacked or zipped PhoneShrink portable Windows x64 package.
#>
param(
    [Parameter(Mandatory)][Alias('ZipPath')][string]$PackagePath,
    [string]$SourceZipPath,
    [string]$RepositoryDir,
    [string]$WorkDir,
    [string[]]$ExtraForbiddenPatterns,
    [switch]$StrictCleanHost
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$objdump = "$root/.tools/msys64/ucrt64/bin/objdump.exe"
$readelf = "$root/.tools/msys64/ucrt64/bin/readelf.exe"
if (!(Test-Path -LiteralPath $objdump -PathType Leaf)) { throw "Missing objdump at $objdump" }
if (!(Test-Path -LiteralPath $readelf -PathType Leaf)) { throw "Missing readelf at $readelf" }

$scratch = if ($WorkDir) { $WorkDir } else { Join-Path $root '.work/verify-release' }
if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }
New-Item -ItemType Directory -Force -Path $scratch | Out-Null

function Assert-PosixZip([string]$ZipFile) {
    $zipFull = (Resolve-Path -LiteralPath $ZipFile).Path
    $archive = [IO.Compression.ZipFile]::OpenRead($zipFull)
    try {
        $badEntries = @($archive.Entries | Where-Object { $_.FullName.Contains('\') })
        if ($badEntries.Count) {
            throw "Non-POSIX backslash entry in ZIP ($zipFull): $($badEntries[0].FullName) (total=$($badEntries.Count))"
        }
        return $archive.Entries.Count
    } finally { $archive.Dispose() }
}

function Invoke-IsolatedTool([string]$Exe, [string]$Arguments, [string]$PathEnv, [hashtable]$ExtraEnv = @{}, [int]$TimeoutMs = 15000) {
    $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.Arguments = $Arguments
    $psi.WorkingDirectory = $scratch
    $psi.Environment['Path'] = $PathEnv
    foreach ($k in $ExtraEnv.Keys) { $psi.Environment[$k] = [string]$ExtraEnv[$k] }
    $p = [Diagnostics.Process]::Start($psi)
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()
    if (!$p.WaitForExit($TimeoutMs)) {
        try { $p.Kill() } catch {}
        throw "Bundled tool timed out after ${TimeoutMs}ms: $Exe $Arguments"
    }
    $stdout = $outTask.GetAwaiter().GetResult()
    $stderr = $errTask.GetAwaiter().GetResult()
    return [pscustomobject]@{ ExitCode = $p.ExitCode; Output = ($stdout + "`n" + $stderr) }
}

function Test-TcpOpen([int]$Port) {
    $c = [Net.Sockets.TcpClient]::new()
    try {
        $ar = $c.BeginConnect([Net.IPAddress]::Loopback, $Port, $null, $null)
        if ($ar.AsyncWaitHandle.WaitOne(150)) {
            $c.EndConnect($ar)
            return $true
        }
        return $false
    } catch {
        return $false
    } finally {
        $c.Dispose()
    }
}

$pkgItem = Get-Item -LiteralPath $PackagePath
$pkgFull = $pkgItem.FullName
$posixSummary = 'directory-input'
if (!$SourceZipPath -and !$pkgItem.PSIsContainer -and $pkgFull -match '-win-x64\.zip$') {
    $candSource = $pkgFull -replace '-win-x64\.zip$', '-corresponding-source.zip'
    if (Test-Path -LiteralPath $candSource -PathType Leaf) { $SourceZipPath = $candSource }
}

# Gate 1: ZIP POSIX path check & unpack into a Chinese-character directory
$cnDirName = -join [char[]]@(0x4E2D, 0x6587, 0x6D4B, 0x8BD5, 0x76EE, 0x5F55)
$cnRoot = Join-Path $scratch $cnDirName
New-Item -ItemType Directory -Force -Path $cnRoot | Out-Null
if ($pkgItem.PSIsContainer) {
    $appDir = Join-Path $cnRoot (Split-Path -Leaf $pkgFull)
    Copy-Item -LiteralPath $pkgFull -Destination $appDir -Recurse -Force
} else {
    $binZipEntries = Assert-PosixZip $pkgFull
    $posixSummary = "win-x64=$binZipEntries"
    if ($SourceZipPath -and (Test-Path -LiteralPath $SourceZipPath -PathType Leaf)) {
        $srcZipEntries = Assert-PosixZip $SourceZipPath
        $posixSummary += ", source=$srcZipEntries"
    }
    [IO.Compression.ZipFile]::ExtractToDirectory($pkgFull, $cnRoot)
    $dirs = @(Get-ChildItem -LiteralPath $cnRoot -Directory)
    $appDir = if ($dirs.Count -eq 1 -and (Test-Path -LiteralPath "$($dirs[0].FullName)/PhoneShrink.exe")) {
        $dirs[0].FullName
    } else { $cnRoot }
}
Write-Host "Gate 1 PASSED (POSIX ZIP & Chinese unpack dir): $posixSummary"

# 1. Zero private or runtime state files
$forbidden = @(Get-ChildItem -LiteralPath $appDir -Recurse -Force | Where-Object {
    $_.Name -match '^(adbkey.*|queue\.sqlite.*|private-.*|\.work.*|data|AVZ-Portable\.ini|write-pairing\.json)$'
})
if ($forbidden.Count) {
    throw "Forbidden private or runtime files found: $($forbidden.FullName -join ', ')"
}

# 2. Required top-level files, tools, and notices
foreach ($req in @(
    'PhoneShrink.exe', 'phoneshrink-thumb.exe', 'qt.conf',
    'libz-1.dll', 'zlib1.dll',
    'LICENSE', 'LICENSE_SCOPE.md', 'THIRD_PARTY_NOTICES.md', 'README.md',
    'platforms/qwindows.dll', 'imageformats/qgif.dll', 'imageformats/qjpeg.dll',
    'tools/ffmpeg.exe', 'tools/ffprobe.exe', 'tools/ffplay.exe',
    'tools/adb.exe', 'tools/AdbWinApi.dll', 'tools/AdbWinUsbApi.dll',
    'tools/oxipng.exe',
    'tools/phoneshrink-replace-aarch64', 'tools/phoneshrink-replace-armv7a', 'tools/phoneshrink-replace-x86_64',
    'licenses/components.tsv', 'licenses/binary-manifest.csv', 'licenses/pe-imports.json',
    'licenses/ffmpeg', 'licenses/libheif/COPYING', 'licenses/libvpl/license.txt',
    'licenses/libvpl/third-party-programs.txt', 'licenses/android-platform-tools/NOTICE.txt',
    'licenses/android-helper/musl-COPYRIGHT.txt', 'licenses/android-helper/zig-LICENSE.txt',
    'licenses/qt6-base', 'licenses/oxipng/LICENSE', 'licenses/x264/COPYING',
    'licenses/lucide-icons/LICENSE', 'licenses/fonts-inter/OFL.txt')) {
    if (!(Test-Path -LiteralPath (Join-Path $appDir $req))) {
        throw "Missing required package entry: $req"
    }
}
$utf8Strict = [Text.UTF8Encoding]::new($false, $true)
function Assert-StrictUtf8NoMojibake([byte[]]$Bytes, [string]$Label, [string[]]$RequiredSubstrings, [int]$MinLines = 5) {
    try {
        $text = $utf8Strict.GetString($Bytes)
    } catch {
        throw "Invalid UTF-8 encoding in ${Label}: $($_.Exception.Message)"
    }
    if ($text -match '\{\{VERSION\}\}') {
        throw "Unresolved {{VERSION}} placeholder in $Label"
    }
    $mojibakeRe = '[\uFFFD\uE000-\uF8FF\u0080-\u009F]|\u951F\u65A4\u62F7|\u00C2\u00A9|\u95C5\u5FCF|\u6FB6\u7470'
    if ($text -cmatch $mojibakeRe) {
        throw "Detected UTF-8/GBK mojibake, PUA, or replacement character in $Label"
    }
    $lineCount = ($text -split "`n").Count
    if ($lineCount -lt $MinLines) {
        throw "Unexpected line count ($lineCount < $MinLines) in $Label (possible broken newlines)"
    }
    foreach ($reqStr in $RequiredSubstrings) {
        if (!$text.Contains($reqStr)) {
            throw "Missing required UTF-8 content in $Label"
        }
    }
    return $text
}

$manifestPaths = @(Import-Csv -LiteralPath (Join-Path $appDir 'licenses/binary-manifest.csv') -Encoding UTF8 | ForEach-Object Path)
foreach ($helperRel in @('tools/phoneshrink-replace-aarch64', 'tools/phoneshrink-replace-armv7a', 'tools/phoneshrink-replace-x86_64')) {
    if ($helperRel -notin $manifestPaths) {
        throw "licenses/binary-manifest.csv missing helper entry: $helperRel"
    }
}
$noticesTitle = '# ' + (-join [char[]]@(0x968F, 0x5305, 0x7B2C, 0x4E09, 0x65B9, 0x7EC4, 0x4EF6, 0x58F0, 0x660E, 0xFF08)) + 'PhoneShrink '
$freetypeCopy = 'copyright ' + [char]0x00A9 + ' The FreeType Project'
$noticesBytes = [IO.File]::ReadAllBytes((Join-Path $appDir 'THIRD_PARTY_NOTICES.md'))
$noticesBody = Assert-StrictUtf8NoMojibake $noticesBytes 'win-x64/THIRD_PARTY_NOTICES.md' @($noticesTitle, $freetypeCopy, 'licenses/components.tsv') 10
if ($noticesBody -match 'third_party/manifests/components\.tsv') {
    throw 'THIRD_PARTY_NOTICES.md has wrong components.tsv path'
}
if ($SourceZipPath -and (Test-Path -LiteralPath $SourceZipPath -PathType Leaf)) {
    $srcCheckZip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $SourceZipPath).Path)
    try {
        $readmeEntry = @($srcCheckZip.Entries | Where-Object { $_.FullName -match '^PhoneShrink-[^/]+-corresponding-source/README\.md$' }) | Select-Object -First 1
        if (!$readmeEntry) {
            throw "Missing top-level README.md in corresponding-source ZIP: $SourceZipPath"
        }
        $ms = [IO.MemoryStream]::new()
        try {
            $es = $readmeEntry.Open()
            try { $es.CopyTo($ms) } finally { $es.Dispose() }
            $readmeBytes = $ms.ToArray()
        } finally { $ms.Dispose() }
        $srcReadmeTitle = '# PhoneShrink ' + (-join [char[]]@(0x5BF9, 0x5E94, 0x6E90, 0x7801, 0xFF08)) + 'Corresponding Source' + [char]0xFF09
        [void](Assert-StrictUtf8NoMojibake $readmeBytes 'corresponding-source/README.md' @($srcReadmeTitle, 'docs/BUILDING.md', 'third-party-sources.tsv') 5)
    } finally { $srcCheckZip.Dispose() }
}

# 3. Zero duplicate DLLs and zero forbidden encoder/ADB DLLs
$dlls = @(Get-ChildItem -LiteralPath $appDir -Recurse -File -Filter '*.dll')
$dups = @($dlls | Group-Object { $_.Name.ToLowerInvariant() } | Where-Object Count -gt 1)
if ($dups.Count) {
    throw "Duplicate DLLs across directories: $(($dups | ForEach-Object Name) -join ', ')"
}
$banned = @($dlls | Where-Object { $_.Name -match 'x265|aom|svtav1|rav1e|openh264|cryptopp|kvazaar|openjp|brotlienc|absl|protobuf' })
if ($banned.Count) {
    throw "Forbidden encoder/legacy DLLs present: $($banned.Name -join ', ')"
}

# 4. Complete PE dependency closure for every bundled EXE/DLL
$peFiles = @(Get-ChildItem -LiteralPath $appDir -Recurse -File | Where-Object Extension -in '.exe', '.dll')
foreach ($pe in $peFiles) {
    Push-Location -LiteralPath $pe.DirectoryName
    try {
        $deps = & $objdump -p $pe.Name | ForEach-Object { if ($_ -match 'DLL Name:\s+(\S+)') { $Matches[1] } }
        if ($LASTEXITCODE -ne 0) { throw "objdump failed on $($pe.FullName)" }
    } finally { Pop-Location }
    foreach ($dep in $deps) {
        if ($dep -match '^(api|ext)-ms-win-' -or (Test-Path -LiteralPath "$env:SystemRoot/System32/$dep")) { continue }
        $inRoot = Test-Path -LiteralPath "$appDir/$dep"
        $inSame = Test-Path -LiteralPath (Join-Path $pe.DirectoryName $dep)
        if (!$inRoot -and !$inSame) {
            throw "Missing PE dependency: $($pe.Name) -> $dep"
        }
    }
}

$toolPath = "$appDir\tools;$appDir;$env:SystemRoot\System32;$env:SystemRoot"
$rootOnlyPath = "$appDir;$env:SystemRoot\System32;$env:SystemRoot"
$rootLeaf = Split-Path -Leaf $root

# Gate 2: Real bundled tools/adb.exe offline end-to-end verification
$listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
$listener.Start()
$adbPort = ([Net.IPEndPoint]$listener.LocalEndpoint).Port
$listener.Stop()
$adbExe = Join-Path $appDir 'tools\adb.exe'
$adbEnv = @{
    ADB_USB                = '0'
    ADB_EMU                = '0'
    ADB_MDNS               = '0'
    ADB_LIBUSB             = '0'
    ADB_REJECT_KILL_SERVER = '1'
    ANDROID_ADB_LOG_PATH   = (Join-Path $scratch 'adb-verify.log')
}
$adbPsi = [Diagnostics.ProcessStartInfo]::new($adbExe)
$adbPsi.UseShellExecute = $false
$adbPsi.RedirectStandardOutput = $true
$adbPsi.RedirectStandardError = $true
$adbPsi.Arguments = "-L tcp:localhost:$adbPort server nodaemon"
$adbPsi.WorkingDirectory = $scratch
$adbPsi.Environment['Path'] = $toolPath
foreach ($k in $adbEnv.Keys) { $adbPsi.Environment[$k] = $adbEnv[$k] }
$adbServer = [Diagnostics.Process]::Start($adbPsi)
$adbOutTask = $adbServer.StandardOutput.ReadToEndAsync()
$adbErrTask = $adbServer.StandardError.ReadToEndAsync()
try {
    $deadline = (Get-Date).AddSeconds(10)
    $ready = $false
    while ((Get-Date) -lt $deadline) {
        if ($adbServer.HasExited) {
            $diag = $adbOutTask.GetAwaiter().GetResult() + "`n" + $adbErrTask.GetAwaiter().GetResult()
            throw "Bundled adb.exe server exited early (code=$($adbServer.ExitCode)): $diag"
        }
        if (Test-TcpOpen $adbPort) { $ready = $true; break }
        Start-Sleep -Milliseconds 100
    }
    if (!$ready) { throw "Bundled adb.exe server failed to listen on 127.0.0.1:$adbPort within 10s" }

    $devRes = Invoke-IsolatedTool $adbExe "-L tcp:localhost:$adbPort devices -l" $toolPath $adbEnv 10000
    if ($devRes.ExitCode -ne 0 -or $devRes.Output -notmatch 'List of devices attached') {
        throw "Bundled adb.exe devices -l failed (exit=$($devRes.ExitCode)): $($devRes.Output)"
    }
} finally {
    if (!$adbServer.HasExited) {
        try { $adbServer.Kill() } catch {}
        [void]$adbServer.WaitForExit(5000)
    }
}
$closeDeadline = (Get-Date).AddSeconds(5)
while ((Get-Date) -lt $closeDeadline -and (Test-TcpOpen $adbPort)) { Start-Sleep -Milliseconds 100 }
if (Test-TcpOpen $adbPort) { throw "Bundled adb.exe port $adbPort still listening after shutdown" }
$lingeringAdb = @(Get-Process -Name 'adb' -ErrorAction SilentlyContinue | Where-Object {
    try { $_.Path -and $_.Path.StartsWith($appDir, [StringComparison]::OrdinalIgnoreCase) } catch { $false }
})
if ($lingeringAdb.Count) {
    throw "Lingering bundled adb.exe process detected: PID=$($lingeringAdb.Id -join ',')"
}
Write-Host "Gate 2 PASSED (Real bundled adb.exe offline e2e): port=$adbPort, devices=OK, lingering=0"

# Gate 3: Real bundled phoneshrink-thumb.exe smoke check (stripped PATH: root + System32 only)
$thumbRes = Invoke-IsolatedTool (Join-Path $appDir 'phoneshrink-thumb.exe') '' $rootOnlyPath @{} 10000
if ($thumbRes.ExitCode -ne 2) {
    throw "phoneshrink-thumb.exe smoke check expected exit 2, got $($thumbRes.ExitCode): $($thumbRes.Output)"
}
Write-Host "Gate 3 PASSED (Real bundled phoneshrink-thumb.exe): exit=2 under stripped PATH"

# Gate 4: Real bundled ffmpeg.exe, ffprobe.exe, ffplay.exe & oxipng.exe capability verification
$ffVer = Invoke-IsolatedTool (Join-Path $appDir 'tools\ffmpeg.exe') '-version' $toolPath
if ($ffVer.ExitCode -ne 0 -or $ffVer.Output -notmatch 'ffmpeg version 9\.1' -or $ffVer.Output -notmatch '--enable-zlib') {
    throw "ffmpeg -version check failed (exit=$($ffVer.ExitCode))"
}
if ($ffVer.Output -match [regex]::Escape($rootLeaf)) {
    throw "ffmpeg -version leaked host workspace path ($rootLeaf)"
}
$ffCodecs = Invoke-IsolatedTool (Join-Path $appDir 'tools\ffmpeg.exe') '-codecs' $toolPath
if ($ffCodecs.ExitCode -ne 0 -or $ffCodecs.Output -notmatch 'DE[^\r\n]*\bpng\b') {
    throw 'ffmpeg -codecs missing png encoder/decoder'
}
foreach ($chk in @(
    @('tools\ffprobe.exe', '-version', 'ffprobe version 9\.1'),
    @('tools\ffplay.exe', '-version', 'ffplay version 9\.1'),
    @('tools\adb.exe', 'version', 'Android Debug Bridge'),
    @('tools\oxipng.exe', '--version', 'oxipng')
)) {
    $r = Invoke-IsolatedTool (Join-Path $appDir $chk[0]) $chk[1] $toolPath
    if ($r.ExitCode -ne 0 -or $r.Output -notmatch $chk[2]) {
        throw "Bundled tool version check failed: $($chk[0]) (exit=$($r.ExitCode))"
    }
}
$cnToolDir = Join-Path $scratch (-join [char[]]@(0x4E2D, 0x6587, 0x20, 0x5DE5, 0x5177, 0x20, 0x9A8C, 0x6536))
New-Item -ItemType Directory -Force -Path $cnToolDir | Out-Null
$testMp4 = Join-Path $cnToolDir ((-join [char[]]@(0x6D4B, 0x8BD5, 0x20, 0x89C6, 0x9891)) + '.mp4')
$testPng = Join-Path $cnToolDir ((-join [char[]]@(0x6D4B, 0x8BD5, 0x20, 0x56FE, 0x7247)) + '.png')
$mp4Res = Invoke-IsolatedTool (Join-Path $appDir 'tools\ffmpeg.exe') "-y -hide_banner -loglevel error -f lavfi -i testsrc2=size=160x120:rate=15:duration=1 -c:v libx264 -pix_fmt yuv420p `"$testMp4`"" $toolPath @{} 30000
if ($mp4Res.ExitCode -ne 0 -or !(Test-Path -LiteralPath $testMp4 -PathType Leaf) -or (Get-Item -LiteralPath $testMp4).Length -le 0) {
    throw "Bundled ffmpeg.exe MP4 test failed (exit=$($mp4Res.ExitCode)): $($mp4Res.Output)"
}
$pngRes = Invoke-IsolatedTool (Join-Path $appDir 'tools\ffmpeg.exe') "-y -hide_banner -loglevel error -f lavfi -i testsrc2=size=128x96:rate=1:duration=1 -frames:v 1 `"$testPng`"" $toolPath @{} 20000
if ($pngRes.ExitCode -ne 0 -or !(Test-Path -LiteralPath $testPng -PathType Leaf) -or (Get-Item -LiteralPath $testPng).Length -le 0) {
    throw "Bundled ffmpeg.exe PNG test failed (exit=$($pngRes.ExitCode)): $($pngRes.Output)"
}
$oxiRes = Invoke-IsolatedTool (Join-Path $appDir 'tools\oxipng.exe') "-o 2 --threads 2 --keep eXIf,display,gAMA,cHRM,mDCV,cLLI `"$testPng`"" $toolPath @{} 20000
if ($oxiRes.ExitCode -ne 0 -or (Get-Item -LiteralPath $testPng).Length -le 0) {
    throw "Bundled oxipng.exe test failed (exit=$($oxiRes.ExitCode)): $($oxiRes.Output)"
}
Write-Host ("Gate 4 PASSED (Real bundled ffmpeg + oxipng under Chinese+space path): mp4={0} B, png={1} B" -f (Get-Item -LiteralPath $testMp4).Length, (Get-Item -LiteralPath $testPng).Length)

# Gate 5: Clean extracted GUI cold-start check under Chinese directory
$launchResult = Join-Path $scratch 'launch-check.json'
$launchArgs = @{
    AppDir          = $appDir
    Result          = $launchResult
    NoAutoUsb       = $true
    TempDirectory   = (Join-Path $scratch 'tmp')
    CloseAfterCheck = $true
}
if ($StrictCleanHost) { $launchArgs['StrictCleanHost'] = $true }
$launchMsg = & "$PSScriptRoot/launch-extracted.ps1" @launchArgs
Write-Host "Gate 5 PASSED (Chinese-path cold start): $launchMsg"

# Gate 6: Binary & text privacy / legacy-brand scan
$patterns = [Collections.Generic.List[string]]::new()
$patterns.Add([regex]::Escape($rootLeaf))
if ($env:USERNAME -and $env:USERNAME.Length -ge 3) { $patterns.Add([regex]::Escape($env:USERNAME)) }
if ($env:USERPROFILE) {
    $patterns.Add([regex]::Escape($env:USERPROFILE))
    $patterns.Add([regex]::Escape($env:USERPROFILE.Replace('\', '/')))
}
foreach ($legacy in @(('Android' + 'VideoZip'), ('AVZ' + 'ThumbDecode'), ('avz-' + 'replace'))) {
    $patterns.Add([regex]::Escape($legacy))
}
if ($ExtraForbiddenPatterns) {
    foreach ($p in $ExtraForbiddenPatterns) {
        if ($p) { $patterns.Add([regex]::Escape($p)) }
    }
}
$scanRegex = [regex]::new(($patterns -join '|'), [Text.RegularExpressions.RegexOptions]::IgnoreCase)
$latin1 = [Text.Encoding]::GetEncoding('iso-8859-1')
$textExts = @('.md', '.txt', '.tsv', '.csv', '.json', '.conf', '.ps1', '.py', '.sh', '.h', '.hpp', '.c', '.cpp', '.cmake', '.xml', '.svg', '.rc', '.qrc', '.yml', '.yaml', '.ini', '.mak', '.gitignore')
$scanHits = [Collections.Generic.List[string]]::new()

function Scan-TextFile([string]$Path, [string]$Label) {
    $content = [IO.File]::ReadAllText($Path)
    $m = $scanRegex.Match($content)
    if ($m.Success) { $scanHits.Add("${Label}: matched '$($m.Value)'") }
}
function Scan-BinaryFile([string]$Path, [string]$Label) {
    $bytes = [IO.File]::ReadAllBytes($Path)
    $m = $scanRegex.Match($latin1.GetString($bytes))
    if ($m.Success) { $scanHits.Add("${Label} (ascii): matched '$($m.Value)'"); return }
    $m16 = $scanRegex.Match([Text.Encoding]::Unicode.GetString($bytes))
    if ($m16.Success) { $scanHits.Add("${Label} (utf16): matched '$($m16.Value)'") }
}

# 6a. Scan unpacked package text files (excluding runtime-created data/) and core PE/ELF binaries
$finishedDirName = -join [char[]]@(0x6210, 0x54C1)
$forbiddenPathRe = [regex]::new(('(^|/)(final-fix-[^/]*|hotfix-[^/]*|refactor-B|private-release-profile\.json|' + $finishedDirName + ')(/|$)'), [Text.RegularExpressions.RegexOptions]::IgnoreCase)
foreach ($f in (Get-ChildItem -LiteralPath $appDir -Recurse -File)) {
    $rel = $f.FullName.Substring($appDir.Length + 1).Replace('\', '/')
    if ($rel -match '^data/') { continue }
    if ($forbiddenPathRe.IsMatch($rel)) { $scanHits.Add("win-x64-path/${rel}: forbidden release path") }
    if ($f.Extension.ToLowerInvariant() -in $textExts -or $f.Name -in 'LICENSE', 'COPYING', 'COPYRIGHT', 'CMakeLists.txt') {
        Scan-TextFile $f.FullName "win-x64/$rel"
    }
}
foreach ($binRel in @('PhoneShrink.exe', 'phoneshrink-thumb.exe', 'avutil-61.dll', 'tools/ffmpeg.exe', 'libheif.dll',
                      'tools/phoneshrink-replace-aarch64', 'tools/phoneshrink-replace-armv7a', 'tools/phoneshrink-replace-x86_64')) {
    $binPath = Join-Path $appDir $binRel
    if (!(Test-Path -LiteralPath $binPath -PathType Leaf)) { throw "Missing core binary for Gate 6 scan: $binRel" }
    Scan-BinaryFile $binPath "win-x64/$binRel"
}

# 6b. Scan corresponding-source.zip text entries (excluding upstream binary/compressed archives)
$scannedSource = $false
if ($SourceZipPath -and (Test-Path -LiteralPath $SourceZipPath -PathType Leaf)) {
    $scannedSource = $true
    $srcZip = [IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $SourceZipPath).Path)
    try {
        foreach ($entry in $srcZip.Entries) {
            if ($entry.FullName.EndsWith('/')) { continue }
            if ($forbiddenPathRe.IsMatch($entry.FullName)) { $scanHits.Add("source-zip-path/$($entry.FullName): forbidden release path"); continue }
            $nameMatch = $scanRegex.Match($entry.FullName)
            if ($nameMatch.Success) { $scanHits.Add("source-zip-name/$($entry.FullName): matched '$($nameMatch.Value)'"); continue }
            $ext = [IO.Path]::GetExtension($entry.Name).ToLowerInvariant()
            if ($ext -in '.xz', '.gz', '.zst', '.asc', '.crate', '.png', '.ico', '.jpg', '.jpeg', '.mp4', '.heic', '.avif', '.webp', '.tiff', '.tif', '.bmp', '.gif', '.ttf', '.otf', '.bin', '.exe', '.dll', '.pdf', '.zip') { continue }
            if ($entry.Length -gt 2MB) { continue }
            $sr = [IO.StreamReader]::new($entry.Open(), [Text.Encoding]::UTF8, $true)
            try { $txt = $sr.ReadToEnd() } finally { $sr.Dispose() }
            $m = $scanRegex.Match($txt)
            if ($m.Success) { $scanHits.Add("source-zip/$($entry.FullName): matched '$($m.Value)'") }
        }
    } finally { $srcZip.Dispose() }
}

# 6c. Scan RepositoryDir text files when provided
$scannedRepo = $false
if ($RepositoryDir -and (Test-Path -LiteralPath $RepositoryDir -PathType Container)) {
    $scannedRepo = $true
    $repoFull = (Resolve-Path -LiteralPath $RepositoryDir).Path.TrimEnd('\', '/')
    foreach ($f in (Get-ChildItem -LiteralPath $repoFull -Recurse -File -Force)) {
        $rel = $f.FullName.Substring($repoFull.Length + 1).Replace('\', '/')
        if ($rel -match '^\.git/') { continue }
        if ($forbiddenPathRe.IsMatch($rel)) { $scanHits.Add("repo-path/${rel}: forbidden release path"); continue }
        $ext = $f.Extension.ToLowerInvariant()
        if ($ext -in '.png', '.ico', '.jpg', '.jpeg', '.mp4', '.heic', '.avif', '.webp', '.tiff', '.tif', '.bmp', '.gif', '.ttf', '.otf', '.bin', '.exe', '.dll', '.xz', '.gz', '.zst', '.zip') { continue }
        if ($f.Length -gt 2MB) { continue }
        Scan-TextFile $f.FullName "repo/$rel"
    }
}

if ($scanHits.Count) {
    throw ("Gate 6 privacy/legacy-brand scan failed ({0} hits):`n  {1}" -f $scanHits.Count, (($scanHits | Select-Object -First 20) -join "`n  "))
}
Write-Host ("Gate 6 PASSED (Privacy & legacy-brand scan: 0 hits; win-x64=yes, sourceZip={0}, repo={1})" -f $scannedSource, $scannedRepo)

# Gate 7: Final real-tool functional matrix gate (3-arch static ELF + FFmpeg 60fps/downmix + FFplay 3s no-deadlock)
$elfSpecs = @(
    @{ Name = 'phoneshrink-replace-aarch64'; Class = 2; Machine = 183 },
    @{ Name = 'phoneshrink-replace-armv7a';  Class = 1; Machine = 40  },
    @{ Name = 'phoneshrink-replace-x86_64';  Class = 2; Machine = 62  }
)
$elfSummary = [Collections.Generic.List[string]]::new()
foreach ($spec in $elfSpecs) {
    $helperPath = Join-Path $appDir ("tools\" + $spec.Name)
    if (!(Test-Path -LiteralPath $helperPath -PathType Leaf)) { throw "Gate 7 missing phone helper: $($spec.Name)" }
    $elfBytes = [IO.File]::ReadAllBytes($helperPath)
    if ($elfBytes.Length -lt 64) { throw "Gate 7 phone helper too small: $($spec.Name) ($($elfBytes.Length) B)" }
    if ($elfBytes[0] -ne 0x7F -or $elfBytes[1] -ne 0x45 -or $elfBytes[2] -ne 0x4C -or $elfBytes[3] -ne 0x46) {
        throw "Gate 7 invalid ELF magic: $($spec.Name)"
    }
    $eiClass = $elfBytes[4]
    $eiData = $elfBytes[5]
    $eType = [BitConverter]::ToUInt16($elfBytes, 16)
    $eMachine = [BitConverter]::ToUInt16($elfBytes, 18)
    if ($eiClass -ne $spec.Class -or $eiData -ne 1 -or $eType -ne 2 -or $eMachine -ne $spec.Machine) {
        throw "Gate 7 unexpected ELF header for $($spec.Name): class=$eiClass data=$eiData type=$eType machine=$eMachine"
    }
    Push-Location -LiteralPath (Split-Path -Parent $helperPath)
    try {
        $dynOut = (& $readelf -d $spec.Name 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $dynOut -notmatch 'There is no dynamic section') {
            throw "Gate 7 phone helper is not statically linked (dynamic section present): $($spec.Name)"
        }
        $phdrOut = (& $readelf -l $spec.Name 2>&1) -join "`n"
        if ($LASTEXITCODE -ne 0 -or $phdrOut -match '\bINTERP\b') {
            throw "Gate 7 phone helper has PT_INTERP dynamic loader: $($spec.Name)"
        }
    } finally { Pop-Location }
    if ($latin1.GetString($elfBytes) -match 'toybox') {
        throw "Gate 7 phone helper references toybox: $($spec.Name)"
    }
    $elfSummary.Add(("{0}={1}B" -f $spec.Name.Replace('phoneshrink-replace-', ''), $elfBytes.Length))
}

$g7Dir = Join-Path $scratch 'gate7-matrix'
New-Item -ItemType Directory -Force -Path $g7Dir | Out-Null
$ffmpegExe = Join-Path $appDir 'tools\ffmpeg.exe'
$ffprobeExe = Join-Path $appDir 'tools\ffprobe.exe'
$ffplayExe = Join-Path $appDir 'tools\ffplay.exe'

$mov60 = Join-Path $g7Dir 'in-60fps-600.mov'
$mkv60 = Join-Path $g7Dir 'in-60fps-1000.mkv'
$downmixMov = Join-Path $g7Dir 'in-downmix.mov'
$playMp4 = Join-Path $g7Dir 'in-ffplay-3s.mp4'

$rMov60 = Invoke-IsolatedTool $ffmpegExe "-y -hide_banner -loglevel error -f lavfi -i testsrc2=s=1360x768:r=60:d=1.2 -video_track_timescale 600 -c:v libx264 -preset ultrafast -pix_fmt yuv420p `"$mov60`"" $toolPath @{} 30000
if ($rMov60.ExitCode -ne 0) { throw "Gate 7 failed generating 60fps MOV (1/600): $($rMov60.Output)" }
$rMkv60 = Invoke-IsolatedTool $ffmpegExe "-y -hide_banner -loglevel error -f lavfi -i testsrc2=s=1360x768:r=60:d=1.2 -c:v libx264 -preset ultrafast -pix_fmt yuv420p `"$mkv60`"" $toolPath @{} 30000
if ($rMkv60.ExitCode -ne 0) { throw "Gate 7 failed generating 60fps MKV (1/1000): $($rMkv60.Output)" }

$g7Encoders = [Collections.Generic.List[string]]::new()
$g7Encoders.Add('libx264')
$nvProbe = Invoke-IsolatedTool $ffmpegExe '-y -hide_banner -loglevel error -f lavfi -i testsrc2=s=256x144:r=30:d=0.2 -frames:v 2 -c:v h264_nvenc -pix_fmt yuv420p -f null -' $toolPath @{} 20000
$nvencTested = ($nvProbe.ExitCode -eq 0)
if ($nvencTested) { $g7Encoders.Add('h264_nvenc') }

foreach ($enc in $g7Encoders) {
    $encExtra = if ($enc -eq 'libx264') { '-preset ultrafast' } else { '-preset p4' }
    foreach ($srcPair in @(@('mov60', $mov60), @('mkv60', $mkv60))) {
        $outMp4 = Join-Path $g7Dir ("out-{0}-{1}.mp4" -f $enc, $srcPair[0])
        $encArgs = "-y -hide_banner -loglevel error -i `"$($srcPair[1])`" -map 0:v:0 -an -fps_mode cfr -fpsmax 30 -c:v $enc $encExtra -profile:v main -level:v 4.0 -bf:v 2 -pix_fmt yuv420p -movflags +faststart `"$outMp4`""
        $rEnc = Invoke-IsolatedTool $ffmpegExe $encArgs $toolPath @{} 30000
        if ($rEnc.ExitCode -ne 0 -or !(Test-Path -LiteralPath $outMp4 -PathType Leaf) -or (Get-Item -LiteralPath $outMp4).Length -le 0) {
            throw "Gate 7 FFmpeg cfr -fpsmax 30 failed ($enc / $($srcPair[0]), exit=$($rEnc.ExitCode)): $($rEnc.Output)"
        }
        $pr = Invoke-IsolatedTool $ffprobeExe "-v error -select_streams v:0 -show_entries stream=profile,level,avg_frame_rate -of default=nw=1 `"$outMp4`"" $toolPath @{} 15000
        $fpsMatch = [regex]::Match($pr.Output, 'avg_frame_rate=(\d+)/(\d+)')
        $outFps = if ($fpsMatch.Success -and [double]$fpsMatch.Groups[2].Value -gt 0) {
            [double]$fpsMatch.Groups[1].Value / [double]$fpsMatch.Groups[2].Value
        } else { 0.0 }
        if ($pr.ExitCode -ne 0 -or $pr.Output -notmatch 'profile=Main' -or $pr.Output -notmatch 'level=40' -or $outFps -le 0 -or $outFps -gt 30.5) {
            throw "Gate 7 output probe failed ($enc / $($srcPair[0]), fps=$outFps): $($pr.Output)"
        }
    }
}

$rDmGen = Invoke-IsolatedTool $ffmpegExe "-y -hide_banner -loglevel error -f lavfi -i testsrc2=s=256x144:r=25:d=1 -f lavfi -i sine=f=440:r=48000:d=1 -af aformat=channel_layouts=downmix -c:v libx264 -preset ultrafast -pix_fmt yuv420p -c:a pcm_s16le `"$downmixMov`"" $toolPath @{} 20000
if ($rDmGen.ExitCode -ne 0) { throw "Gate 7 failed generating downmix MOV: $($rDmGen.Output)" }
$downmixOut = Join-Path $g7Dir 'out-downmix-aac.mp4'
$rDmEnc = Invoke-IsolatedTool $ffmpegExe "-y -hide_banner -loglevel error -i `"$downmixMov`" -map 0:v:0 -map 0:a:0 -c:v libx264 -preset ultrafast -pix_fmt yuv420p -c:a aac -ac:a:0 2 -b:a:0 128k `"$downmixOut`"" $toolPath @{} 20000
if ($rDmEnc.ExitCode -ne 0 -or !(Test-Path -LiteralPath $downmixOut -PathType Leaf) -or (Get-Item -LiteralPath $downmixOut).Length -le 0) {
    throw "Gate 7 2-ch downmix AAC encode failed (exit=$($rDmEnc.ExitCode)): $($rDmEnc.Output)"
}
$prDm = Invoke-IsolatedTool $ffprobeExe "-v error -select_streams a:0 -show_entries stream=codec_name,channels -of default=nw=1 `"$downmixOut`"" $toolPath @{} 15000
if ($prDm.ExitCode -ne 0 -or $prDm.Output -notmatch 'codec_name=aac' -or $prDm.Output -notmatch 'channels=2') {
    throw "Gate 7 downmix AAC probe failed: $($prDm.Output)"
}

$rD3dNv12 = Invoke-IsolatedTool $ffmpegExe '-y -hide_banner -loglevel error -init_hw_device d3d11va=ps_d3d:0 -filter_hw_device ps_d3d -f lavfi -i testsrc2=s=256x144:r=30:d=0.2 -frames:v 2 -vf format=nv12,hwupload -f null -' $toolPath @{} 20000
if ($rD3dNv12.ExitCode -ne 0) {
    throw "Gate 7 bundled ffmpeg d3d11va hwupload (nv12) failed (exit=$($rD3dNv12.ExitCode)): $($rD3dNv12.Output)"
}
$rD3dP010 = Invoke-IsolatedTool $ffmpegExe '-y -hide_banner -loglevel error -init_hw_device d3d11va=ps_d3d:0 -filter_hw_device ps_d3d -f lavfi -i testsrc2=s=256x144:r=30:d=0.2 -frames:v 2 -vf format=p010le,hwupload -f null -' $toolPath @{} 20000
if ($rD3dP010.ExitCode -ne 0) {
    throw "Gate 7 bundled ffmpeg d3d11va hwupload (p010le) failed (exit=$($rD3dP010.ExitCode)): $($rD3dP010.Output)"
}

$rPlayGen = Invoke-IsolatedTool $ffmpegExe "-y -hide_banner -loglevel error -f lavfi -i testsrc2=s=160x120:r=30:d=3 -f lavfi -i sine=f=440:r=48000:d=3 -c:v libx264 -preset ultrafast -pix_fmt yuv420p -c:a aac -ac 2 -b:a 96k `"$playMp4`"" $toolPath @{} 30000
if ($rPlayGen.ExitCode -ne 0) { throw "Gate 7 failed generating 3s ffplay test video: $($rPlayGen.Output)" }

$playPsi = [Diagnostics.ProcessStartInfo]::new($ffplayExe)
$playPsi.UseShellExecute = $false
$playPsi.CreateNoWindow = $true
$playPsi.RedirectStandardOutput = $true
$playPsi.RedirectStandardError = $true
$playPsi.Arguments = "-hide_banner -loglevel error -nostats -autoexit -protocol_whitelist file `"$playMp4`""
$playPsi.WorkingDirectory = $g7Dir
$playPsi.Environment['Path'] = $toolPath
$playPsi.Environment['SDL_VIDEODRIVER'] = 'dummy'
$playPsi.Environment['SDL_AUDIODRIVER'] = 'dummy'
$playSw = [Diagnostics.Stopwatch]::StartNew()
$playProc = [Diagnostics.Process]::Start($playPsi)
try {
    # Deliberately do NOT read stderr/stdout while running to catch any 2-second pipe deadlock regression.
    if (!$playProc.WaitForExit(10000)) {
        try { $playProc.Kill() } catch {}
        [void]$playProc.WaitForExit(3000)
        throw "Gate 7 bundled ffplay.exe deadlocked/timed out (>10s) on 3s video with unread stderr pipe"
    }
    $playSw.Stop()
    $playErr = $playProc.StandardError.ReadToEnd()
    if ($playProc.ExitCode -ne 0) {
        throw "Gate 7 bundled ffplay.exe exited with code $($playProc.ExitCode): $playErr"
    }
} finally {
    $playProc.Dispose()
}
Write-Host ("Gate 7 PASSED (3-arch static ELF [{0}]; FFmpeg 60fps MOV/MKV cfr -fpsmax 30 [{1}] + downmix AAC=OK + d3d11va hwupload[nv12+p010le]=OK; FFplay 3s dummy no-deadlock={2}ms rc=0)" -f ($elfSummary -join ', '), ($g7Encoders -join '+'), $playSw.ElapsedMilliseconds)
Write-Host ("Package verification PASSED: {0} ({1} PE binaries, 0 duplicate DLLs, 0 forbidden DLLs)" -f $appDir, $peFiles.Count)
