param(
    [Parameter(Mandatory = $true)][string]$BinaryPath,
    [Parameter(Mandatory = $true)][string]$SearchDir,
    [Parameter(Mandatory = $true)][string]$DestDir
)
$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsInstall = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsInstall) {
    $vsInstall = & $vswhere -latest -property installationPath
}
$dumpbin = Get-ChildItem -Path "$vsInstall\VC\Tools\MSVC" -Filter dumpbin.exe -Recurse |
    Where-Object { $_.FullName -like "*Hostx64\x64*" } |
    Select-Object -First 1 -ExpandProperty FullName
if (-not $dumpbin) {
    throw "dumpbin.exe not found under $vsInstall"
}

New-Item -ItemType Directory -Force -Path $DestDir | Out-Null

$queue = [System.Collections.Generic.Queue[string]]::new()
$seen = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
$queue.Enqueue((Resolve-Path $BinaryPath).Path)

$copied = @()
while ($queue.Count -gt 0) {
    $cur = $queue.Dequeue()
    $out = & $dumpbin /nologo /dependents $cur
    if ($LASTEXITCODE -ne 0) {
        throw "dumpbin failed for $cur"
    }
    foreach ($line in $out) {
        if ($line -match '^\s+([A-Za-z0-9_.+-]+\.dll)\s*$') {
            $dllName = $Matches[1]
            $cand = Join-Path $SearchDir $dllName
            if ((Test-Path $cand) -and $seen.Add($dllName)) {
                Copy-Item -Path $cand -Destination $DestDir -Force
                $copied += $dllName
                $queue.Enqueue($cand)
            }
        }
    }
}

Write-Host "[zeroshader] Collected $($copied.Count) runtime DLLs for $(Split-Path $BinaryPath -Leaf): $($copied -join ', ')"
