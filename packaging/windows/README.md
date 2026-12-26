# DSCO for Windows

Extract the entire setup ZIP, then double-click **Install-DSCO.cmd**. After setup, open **DSCO** from Start or select **DSCO** in a new Windows Terminal window. From PowerShell, `wt -p DSCO` opens the same profile.

## First-time Windows setup

Use Windows 11 or Windows 10 version 2004 (build 19041) or newer. DSCO runs inside Ubuntu 24.04 under WSL. The double-click installer offers to start Microsoft’s WSL setup when Ubuntu is missing. Restart if prompted, open Ubuntu to create your Linux user, then rerun the DSCO installer as your ordinary Windows user. To install the prerequisite manually, run the command below in administrator PowerShell. [Microsoft WSL installation guide](https://learn.microsoft.com/en-us/windows/wsl/install)

```powershell
wsl --install -d Ubuntu-24.04
```

Setup installs the Ubuntu runtime libraries through apt, downloads the published DSCO binary for the Linux CPU, checks its release SHA-256, and runs its version check before replacing `~/.local/bin/dsco`. Ubuntu may ask for your Linux password to install libraries. Release v1.1.0 provides the x64 archive. Arm64 requires a release containing `dsco-linux-arm64.tar.gz`.

For a checkout, open `packaging\windows\Install-DSCO.cmd`. To select a differently named Ubuntu 24.04 installation or pin an existing release, run this from the installer folder.

```powershell
.\Install-DSCO.cmd -Distribution Ubuntu-24.04 -Release v1.1.0
```

## Use DSCO

The Start shortcut and Windows Terminal profile open the text interface. If setup finds `wezterm-gui.exe` on PATH, it also adds **DSCO (WezTerm)** to Start for the pixel interface. You can also open your Ubuntu distribution in WezTerm and run `~/.local/bin/dsco --native`. WezTerm implements Kitty graphics. Kitty's separate remote-control commands require Kitty itself. Graphics availability also depends on what the connection to the terminal passes through. [WezTerm features](https://wezterm.org/features.html) · [WezTerm WSL domains](https://wezterm.org/config/lua/WslDomain.html)

DSCO uses the Linux user's home for sessions and configuration. Start it from a project directory inside Ubuntu to work on that project. Windows drives are available under paths such as `/mnt/c`. To check the installed version from PowerShell, run the following command.

```powershell
wsl -d Ubuntu-24.04 --cd ~ --exec ./.local/bin/dsco --version
```

Rerun the installer to update the runtime and shortcuts. To remove them, delete `~/.local/bin/dsco` inside Ubuntu, the DSCO shortcuts under `shell:Programs`, and `%LOCALAPPDATA%\Microsoft\Windows Terminal\Fragments\DSCO\dsco.json`.
