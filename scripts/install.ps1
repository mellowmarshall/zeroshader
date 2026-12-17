# ZeroShader 1-line installer for Windows (PowerShell)
# Usage: irm https://raw.githubusercontent.com/mellowmarshall/zeroshader/main/scripts/install.ps1 | iex
$ErrorActionPreference = "Stop"

$Repo = if ($env:ZEROSHADER_REPO) { $env:ZEROSHADER_REPO } else { "mellowmarshall/zeroshader" }
$InstallRoot = Join-Path $env:LOCALAPPDATA "ZeroShader"
$BinDir = Join-Path $InstallRoot "bin"
$ModelsDir = Join-Path $InstallRoot "models"
$ProgramDataRoot = if ($env:ProgramData) { $env:ProgramData } else { "C:\ProgramData" }
$ObsPluginRoot = Join-Path $ProgramDataRoot "obs-studio\plugins\obs-zeroshader"
$Asset = "zeroshader-windows-x86_64.zip"
$Url = "https://github.com/$Repo/releases/latest/download/$Asset"

$TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("zeroshader_" + [System.Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $TmpDir, $BinDir, $ModelsDir | Out-Null
$ObsInstalled = $false

try {
    Write-Host "[zeroshader] Downloading $Url ..."
    $ZipPath = Join-Path $TmpDir $Asset
    Invoke-WebRequest -Uri $Url -OutFile $ZipPath
    Expand-Archive -Path $ZipPath -DestinationPath $TmpDir -Force

    Copy-Item -Path (Join-Path $TmpDir "bin\*") -Destination $BinDir -Force
    Copy-Item -Path (Join-Path $TmpDir "models\*.h264") -Destination $ModelsDir -Force

    $ObsDll = Join-Path $TmpDir "obs-plugin\obs-zeroshader.dll"
    if (Test-Path $ObsDll) {
        try {
            $ObsBin = Join-Path $ObsPluginRoot "bin\64bit"
            $ObsData = Join-Path $ObsPluginRoot "data\models"
            New-Item -ItemType Directory -Force -Path $ObsBin, $ObsData | Out-Null
            Copy-Item -Path $ObsDll -Destination $ObsBin -Force
            Copy-Item -Path (Join-Path $TmpDir "models\*.h264") -Destination $ObsData -Force
            $ObsInstalled = $true
            Write-Host "[zeroshader] Installed OBS Studio plugin -> $ObsPluginRoot"
        } catch {
            Write-Warning "[zeroshader] Could not write to $ObsPluginRoot ($($_.Exception.Message)). Re-run PowerShell as Administrator or use obs-zeroshader-windows-x64-installer.exe from GitHub Releases."
        }
    }

    $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    if ($UserPath -notlike "*$BinDir*") {
        [Environment]::SetEnvironmentVariable("Path", "$UserPath;$BinDir", "User")
        Write-Host "[zeroshader] Added $BinDir to user PATH (open a new terminal to use 'zeroshader')."
    }

    if (Get-Command uv -ErrorAction SilentlyContinue) {
        uv tool install --force "git+https://github.com/$Repo.git#subdirectory=mcp"
    } elseif (Get-Command python -ErrorAction SilentlyContinue) {
        python -m pip install --user --upgrade "git+https://github.com/$Repo.git#subdirectory=mcp"
    }

    if ($ObsInstalled) {
        Write-Host "`n[zeroshader] Installed! Restart OBS Studio -> Source Filters -> + -> ZeroShader H.264 CV."
    } else {
        Write-Host "`n[zeroshader] CLI installed! To install the OBS Studio plugin, run obs-zeroshader-windows-x64-installer.exe from https://github.com/$Repo/releases/latest."
    }
} finally {
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
}
