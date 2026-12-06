#Requires -Version 5.1
#Requires -RunAsAdministrator
[CmdletBinding()]
param([string]$PackageRoot = $PSScriptRoot)
$ErrorActionPreference = 'Stop'
if ((Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS').SystemProductName -ne 'Pujjogatwin') {
    throw 'This package is for the Pujjogatwin board.'
}
$log = Join-Path $PackageRoot ('install-' + (Get-Date -Format yyyyMMdd-HHmmss) + '.txt')
$controller = $null
foreach ($phase in 'stage','install') {
    foreach ($name in 'pujamp','rt5682s','pujaudio') {
        $inf = Join-Path $PackageRoot "$name\$name.inf"
        $pnpArgs = @('/add-driver', $inf)
        if ($phase -eq 'install') { $pnpArgs += '/install' }
        $result = & "$env:SystemRoot\System32\pnputil.exe" @pnpArgs
        $rc = $LASTEXITCODE
        "[$phase] $name (exit $rc)" | Tee-Object -FilePath $log -Append
        $result | Tee-Object -FilePath $log -Append
        if ($rc -notin 0,3010) { throw "PnPUtil failed. See $log" }
        if ($phase -eq 'stage') {
            $ids = @([regex]::Matches(($result -join ' '),'(?i)\boem[0-9]+\.inf\b') |
                ForEach-Object Value | Select-Object -Unique)
            if ($ids.Count -ne 1) { throw "Cannot identify the staged INF. See $log" }
            if ($name -eq 'pujaudio') { $controller = $ids[0] }
        }
        if ($rc -eq 3010) { Write-Warning 'Save your work before restarting Windows.' }
    }
}
$driver = Get-WindowsDriver -Online -Driver $controller
$tray = Join-Path (Split-Path $driver.OriginalFileName) 'PujAudioTray.exe'
if (!(Test-Path -LiteralPath $tray -PathType Leaf)) { throw 'Tray executable missing from the staged controller.' }
$run = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if (!(Test-Path $run)) { New-Item $run | Out-Null }
New-ItemProperty -LiteralPath $run -Name 'PujjogatwinAudioTray' -PropertyType String -Value ('"' + $tray + '"') -Force | Out-Null
Write-Output "Registered for this user's next sign-in: $tray"
