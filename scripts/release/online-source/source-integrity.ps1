function Test-LockedSourceArchive([string]$File, [long]$Bytes, [string]$Sha256) {
    $item = Get-Item -LiteralPath $File
    !$item.PSIsContainer -and !($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -and
        $item.Length -eq $Bytes -and
        (Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash -ieq $Sha256
}

function Get-LockedSourceArchive([string]$Root, $Row, [scriptblock]$Download) {
    $name = [string]$Row.File
    $leaf = '[A-Za-z0-9][A-Za-z0-9._+-]*'
    if ($name -cmatch "^$leaf\.src\.tar\.zst$") {
        $url = "https://repo.msys2.org/mingw/sources/$name"
    } elseif ($name -cmatch "^oxipng-crates/$leaf\.crate$") {
        $parts = ([uri]$Row.Origin).AbsolutePath.Split('/')
        $archive = $name.Substring('oxipng-crates/'.Length)
        if ($parts.Length -ne 4 -or $parts[2] -cnotmatch '^[A-Za-z0-9_-]+$' -or
            !$archive.StartsWith($parts[2] + '-', [StringComparison]::Ordinal)) {
            throw "Unexpected crate URL: $name"
        }
        $url = "https://static.crates.io/crates/$($parts[2])/$archive"
    } else {
        throw "Unexpected source path: $name"
    }
    if ($Row.Origin -cne $url) { throw "Unexpected source URL: $name" }
    if ($Row.SHA256 -cnotmatch '^[0-9a-f]{64}$' -or $Row.Bytes -notmatch '^[1-9][0-9]*$') {
        throw "Missing trusted source size or SHA-256: $name"
    }
    $bytes = [long]$Row.Bytes
    $file = Join-Path $Root $name
    foreach ($dir in @($Root, (Split-Path -Parent $file)) | Select-Object -Unique) {
        $item = Get-Item -LiteralPath $dir
        if (!$item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Use a regular extracted source directory: $dir"
        }
    }
    if (Get-Item -LiteralPath $file -Force -ErrorAction SilentlyContinue) {
        if (!(Test-LockedSourceArchive $file $bytes $Row.SHA256)) {
            throw "Existing file failed verification; move it aside before retrying: $file"
        }
        return
    }
    $partial = "$file.$([guid]::NewGuid().ToString('N')).download"
    $created = [IO.File]::Open($partial, [IO.FileMode]::CreateNew)
    $created.Dispose()
    try {
        & $Download $url $partial
        if (!(Test-LockedSourceArchive $partial $bytes $Row.SHA256)) {
            throw "Downloaded file failed verification: $name"
        }
        [IO.File]::Move($partial, $file)
    } finally {
        if ([IO.File]::Exists($partial)) { [IO.File]::Delete($partial) }
    }
}
