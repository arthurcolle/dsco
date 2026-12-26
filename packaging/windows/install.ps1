# Run from Windows PowerShell or PowerShell 7 on Windows.
[CmdletBinding()]
param(
    [ValidatePattern('^[A-Za-z0-9][A-Za-z0-9._-]*$')]
    [string]$Distribution = 'Ubuntu-24.04',
    [ValidatePattern('^(latest|v[0-9]+\.[0-9]+\.[0-9]+([.-][A-Za-z0-9.-]+)?)$')]
    [string]$Release = 'latest',
    [switch]$OfferWslSetup
)
$ErrorActionPreference = 'Stop'
if ($env:OS -ne 'Windows_NT') { throw 'Run this installer on the destination Windows PC.' }

$wsl = Join-Path ([Environment]::SystemDirectory) 'wsl.exe'
$setup = "In administrator PowerShell run wsl --install -d $Distribution. Restart if requested, open the distro to create your Linux user, then rerun this installer."
if (!(Test-Path $wsl)) { throw $setup }
& $wsl --distribution $Distribution --exec /bin/true
if ($LASTEXITCODE -ne 0) {
    if ($OfferWslSetup -and (Read-Host "Start Microsoft's WSL installer for $Distribution now? [y/N]") -match '^(y|yes)$') {
        $process = Start-Process -FilePath $wsl -ArgumentList "--install -d $Distribution --no-launch" -Verb RunAs -Wait -PassThru
        if ($process.ExitCode -notin 0, 3010) { throw "WSL setup exited with code $($process.ExitCode). $setup" }
        Write-Host "Restart if requested, open $Distribution and create your Linux user, then double-click Install-DSCO.cmd again."
        return
    }
    throw $setup
}

# WSL translates the Windows working directory. A relative script name also
# works when the download directory contains spaces or non-ASCII characters.
Push-Location -LiteralPath $PSScriptRoot
try {
    & $wsl --distribution $Distribution --exec /bin/bash ./install-wsl.sh $Release
    if ($LASTEXITCODE -ne 0) { throw "DSCO installation in $Distribution failed (exit $LASTEXITCODE)." }
} finally {
    Pop-Location
}

$arguments = "--distribution $Distribution --cd ~ --exec /usr/bin/env DSCO_KITTY_GRAPHICS=0 ./.local/bin/dsco --tui"
$programs = [Environment]::GetFolderPath('Programs')
$shell = New-Object -ComObject WScript.Shell
$shortcut = $shell.CreateShortcut((Join-Path $programs 'DSCO.lnk'))
$shortcut.TargetPath = $wsl
$shortcut.Arguments = $arguments
$shortcut.Save()

$wezterm = Get-Command wezterm-gui.exe -CommandType Application -ErrorAction SilentlyContinue
if ($wezterm) {
    $pixels = $shell.CreateShortcut((Join-Path $programs 'DSCO (WezTerm).lnk'))
    $pixels.TargetPath = $wezterm.Source
    $pixels.Arguments = ('start --domain WSL:{0} -- /bin/sh -c "exec ~/.local/bin/dsco --native"' -f $Distribution)
    $pixels.Save()
}

# Terminal discovers this per-user fragment alongside its existing profiles.
$fragment = @{
    profiles = @(@{
        guid = '{40a26a39-e753-4b50-9901-3e4e9a612830}'
        name = 'DSCO'
        commandline = "wsl.exe $arguments"
    })
}
$dir = Join-Path $env:LOCALAPPDATA 'Microsoft\Windows Terminal\Fragments\DSCO'
[IO.Directory]::CreateDirectory($dir) | Out-Null
$path = Join-Path $dir 'dsco.json'
$tmp = Join-Path $dir ([Guid]::NewGuid().ToString() + '.tmp')
try {
    [IO.File]::WriteAllText($tmp, ($fragment | ConvertTo-Json -Depth 4), [Text.UTF8Encoding]::new($false))
    if ([IO.File]::Exists($path)) { [IO.File]::Replace($tmp, $path, [System.Management.Automation.Language.NullString]::Value) }
    else { [IO.File]::Move($tmp, $path) }
} finally {
    if ([IO.File]::Exists($tmp)) { [IO.File]::Delete($tmp) }
}
Write-Host "Open DSCO from Start, or run wt -p DSCO in a new Windows Terminal window."
Write-Host "Inside $Distribution, run ~/.local/bin/dsco. Sessions and configuration live in that Linux user's home."
