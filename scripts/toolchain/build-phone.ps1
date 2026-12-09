param([string]$OutputDir)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$zig = Join-Path $root '.tools/zig-x86_64-windows-0.15.2/zig.exe'
if (!(Test-Path -LiteralPath $zig)) {
    throw "Zig toolchain not found at $zig"
}
$build = Join-Path $root 'build/phone-helper'
$out = if ($OutputDir) { $OutputDir } else { Join-Path $root '.tools/bin/phone' }
New-Item -Force -ItemType Directory $build, $out | Out-Null

$src = Join-Path $root 'src/phone/replace_in_place.c'
$targets = @(
    @{ Name = 'phoneshrink-replace-aarch64'; Triple = 'aarch64-linux-musl' },
    @{ Name = 'phoneshrink-replace-armv7a';  Triple = 'arm-linux-musleabihf' },
    @{ Name = 'phoneshrink-replace-x86_64';  Triple = 'x86_64-linux-musl' }
)
$built = @()
foreach ($t in $targets) {
    $exe = Join-Path $out $t.Name
    $sub = [Diagnostics.ProcessStartInfo]::new($zig)
    $sub.UseShellExecute = $false
    $sub.WorkingDirectory = $build
    $sub.Environment['ZIG_GLOBAL_CACHE_DIR'] = Join-Path $build 'global-cache'
    $sub.Environment['ZIG_LOCAL_CACHE_DIR'] = Join-Path $build 'local-cache'
    $sub.Environment['TEMP'] = $sub.Environment['TMP'] = Join-Path $root '.work/tmp'
    $argTokens = @(
        'cc', '-target', $t.Triple, '-static', '-O2', '-s',
        '-Wall', '-Wextra', '-Werror',
        ('"{0}"' -f $src), '-o', ('"{0}"' -f $exe)
    )
    $sub.Arguments = $argTokens -join ' '
    $p = [Diagnostics.Process]::Start($sub)
    $p.WaitForExit()
    if ($p.ExitCode) { throw "Android helper compiler failed for $($t.Triple) ($($p.ExitCode))" }
    $built += $exe
}
Get-Item -LiteralPath $built | Select-Object FullName, Length
