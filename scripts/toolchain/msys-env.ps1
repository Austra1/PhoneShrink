$Project = (Resolve-Path "$PSScriptRoot/../..").Path
$Msys = "$Project/.tools/msys64"
$WinBash = "$Msys/usr/bin/bash.exe"

function Enter-ProjectMsys {
    $work = "$Project/.work"
    New-Item -ItemType Directory -Force -Path "$work/home", "$work/tmp", "$work/cache", "$work/home/config" | Out-Null
    $posixWork = & "$Msys/usr/bin/cygpath.exe" -u $work
    if ($LASTEXITCODE -ne 0 -or !$posixWork) {
        throw "Cannot convert the project work directory for MSYS2: $work"
    }
    $env:TEMP = $env:TMP = "$work/tmp"
    $env:MSYSTEM = 'UCRT64'
    $env:CHERE_INVOKING = '1'
    $env:MSYS2_ENV_CONV_EXCL = 'HOME;TMPDIR;XDG_CACHE_HOME;XDG_CONFIG_HOME'
    $env:HOME = "$posixWork/home"
    $env:TMPDIR = "$posixWork/tmp"
    $env:XDG_CACHE_HOME = "$posixWork/cache"
    $env:XDG_CONFIG_HOME = "$posixWork/home/config"
    # MSYS Bash and Win32 subprocesses only see project-isolated tool directories.
    $env:Path = "$Msys/ucrt64/bin;$Msys/usr/bin;$env:SystemRoot/System32;$env:SystemRoot"
    foreach ($name in 'BASH_ENV','ENV','CC','CXX','CFLAGS','CXXFLAGS','LDFLAGS',
                      'PKG_CONFIG_PATH','PKG_CONFIG_LIBDIR','PKG_CONFIG_SYSROOT_DIR',
                      'CMAKE_PREFIX_PATH','CMAKE_TOOLCHAIN_FILE') {
        Remove-Item "Env:$name" -ErrorAction SilentlyContinue
    }
}
