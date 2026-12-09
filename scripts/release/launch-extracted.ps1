param(
    [Parameter(Mandatory)][string]$AppDir,
    [Parameter(Mandatory)][string]$Result,
    [switch]$NoAutoUsb,
    [string]$TempDirectory,
    [switch]$CloseAfterCheck,
    [switch]$StrictCleanHost
)
$ErrorActionPreference = 'Stop'
$app = (Resolve-Path -LiteralPath $AppDir).Path
$exe = Join-Path $app 'PhoneShrink.exe'
$workspaceFolder = 'data'

$s = [Diagnostics.ProcessStartInfo]::new($exe)
$s.UseShellExecute = $false
if ($NoAutoUsb) { $s.Arguments = '--no-auto-usb' }
$s.WorkingDirectory = $PSScriptRoot
$s.Environment['Path'] = "$env:SystemRoot\System32;$env:SystemRoot"
$s.Environment['QT_PLUGIN_PATH'] = "$PSScriptRoot/nonexistent-plugin-directory"
$s.Environment['QT_QPA_PLATFORM'] = 'deliberately-invalid-platform'
$temp = if ($TempDirectory) { $TempDirectory } else { "$PSScriptRoot/../../.work/tmp" }
New-Item -ItemType Directory -Force -Path $temp | Out-Null
$s.Environment['TEMP'] = $s.Environment['TMP'] = (Resolve-Path -LiteralPath $temp).Path

$p = [Diagnostics.Process]::Start($s)
try {
    if (!$p.WaitForInputIdle(12000)) { throw 'Release window did not reach input idle' }
    $deadline = (Get-Date).AddSeconds(12)
    do {
        $p.Refresh()
        $workspace = Test-Path -LiteralPath "$app/$workspaceFolder/runtime/queue/queue.sqlite"
        if ($p.MainWindowHandle -ne 0 -and $workspace) { break }
        Start-Sleep -Milliseconds 200
    } while ((Get-Date) -lt $deadline)

    $modules = @($p.Modules | ForEach-Object FileName)
    $system = [Environment]::GetFolderPath('Windows').TrimEnd('\') + '\'
    $outside = @($modules | Where-Object {
        !$_.StartsWith("$app\", [StringComparison]::OrdinalIgnoreCase) -and
        !$_.StartsWith($system, [StringComparison]::OrdinalIgnoreCase)
    })
    $packagedNames = @{}
    Get-ChildItem -LiteralPath $app -Force -Recurse -File -Filter '*.dll' | ForEach-Object {
        $packagedNames[$_.Name] = $true
    }
    $external = @(foreach ($path in $outside) {
        $info = $null
        try { $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($path) } catch { }
        $leaf = [IO.Path]::GetFileName($path)
        [ordered]@{
            path = $path
            company = $info.CompanyName
            product = $info.ProductName
            description = $info.FileDescription
            classification = if ($packagedNames.ContainsKey($leaf)) {
                'packaged-dependency-loaded-from-outside'
            } else {
                'external-hook-injected'
            }
        }
    })
    $leaks = @($external | Where-Object classification -eq 'packaged-dependency-loaded-from-outside')
    $moduleGate = if ($leaks.Count) {
        'dependency-leak'
    } elseif ($outside.Count) {
        'external-hook-injected'
    } else {
        'clean'
    }
    $data = [ordered]@{
        executable = $exe
        processId = $p.Id
        title = $p.MainWindowTitle
        noAutoUsb = [bool]$NoAutoUsb
        inheritedWorkingDirectory = $s.WorkingDirectory
        path = $s.Environment['Path']
        administrator = ([Security.Principal.WindowsPrincipal]::new(
            [Security.Principal.WindowsIdentity]::GetCurrent()
        ).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator))
        windows = [Environment]::OSVersion.Version.ToString()
        workspaceCreated = $workspace
        modulesOutsideAppAndWindows = $outside
        externalModuleDetails = $external
        moduleGate = $moduleGate
        packageModules = @($modules |
            Where-Object { $_.StartsWith("$app\", [StringComparison]::OrdinalIgnoreCase) } |
            ForEach-Object { $_.Substring($app.TrimEnd('\','/').Length + 1) })
    }
    $data | ConvertTo-Json -Depth 6 | Set-Content -Encoding utf8 -LiteralPath $Result

    if ($leaks.Count) {
        throw "Application loaded a bundled dependency from outside the ZIP; see actual paths in $Result"
    }
    if ($outside.Count) {
        $msg = "Third-party host modules injected ($($outside -join ', ')); classified as external-hook-injected (see $Result)."
        if ($StrictCleanHost) {
            throw "$msg Re-run on a clean host without overlays/input-method hooks to pass -StrictCleanHost."
        }
        Write-Warning $msg
    }
    if ($p.MainWindowHandle -eq 0 -or !$workspace -or $data.administrator -or
        ('platforms\qwindows.dll' -notin $data.packageModules) -or
        ('libsqlite3-0.dll' -notin $data.packageModules)) {
        throw "Release idle/window/module verification failed; see $Result"
    }
    "Release window PID $($p.Id) (moduleGate=$moduleGate)"
} finally {
    if ($CloseAfterCheck -and !$p.HasExited) {
        [void]$p.CloseMainWindow()
        if (!$p.WaitForExit(10000)) {
            $p.Kill()
            $p.WaitForExit()
            throw 'The verification instance had to be closed forcibly'
        }
    }
}
