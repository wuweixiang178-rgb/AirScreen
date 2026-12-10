# AirScreen Virtual Display Driver Installer & Custom 3:2 Mode Provisioner
# Requires Administrator. Supports the bundled signed Parsec VDD payload (driver\mm.inf)
# or an already installed Parsec Virtual Display Driver.

param(
    [ValidateSet("install", "uninstall", "status")]
    [string]$Action = "install"
)

$ErrorActionPreference = 'Continue'
$PkgRoot = Split-Path -Parent $PSCommandPath
$ParentRoot = Split-Path -Parent $PkgRoot

if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "[..] Elevating to Administrator privileges..." -ForegroundColor Yellow
    Start-Process powershell.exe -Verb RunAs -ArgumentList "-ExecutionPolicy Bypass -NoProfile -File `"$PSCommandPath`" -Action $Action"
    exit
}

$ClassGuid = '4D36E968-E325-11CE-BFC1-08002BE10318'
$HardwareId = 'Root\Parsec\VDA'

function Find-Nefcon {
    $candidates = @(
        (Join-Path $PkgRoot 'nefconw.exe'),
        (Join-Path $ParentRoot 'nefconw.exe'),
        (Join-Path $PkgRoot 'driver\nefconw.exe'),
        (Join-Path $ParentRoot 'driver\nefconw.exe'),
        (Join-Path ${env:ProgramFiles} 'Parsec Virtual Display Driver\nefconw.exe'),
        (Join-Path ${env:ProgramFiles(x86)} 'Parsec Virtual Display Driver\nefconw.exe')
    )
    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c)) { return $c }
    }
    return $null
}

function Find-VddInf {
    $candidates = @(
        (Join-Path $PkgRoot 'driver\mm.inf'),
        (Join-Path $ParentRoot 'driver\mm.inf'),
        (Join-Path $PkgRoot 'driver\ParsecVDD.inf'),
        (Join-Path $ParentRoot 'driver\ParsecVDD.inf'),
        (Join-Path ${env:ProgramFiles} 'Parsec Virtual Display Driver\driver\mm.inf')
    )
    foreach ($c in $candidates) {
        if ($c -and (Test-Path -LiteralPath $c)) { return $c }
    }
    return $null
}

$Nefcon = Find-Nefcon
$VddInf = Find-VddInf

if ($Action -eq 'status') {
    $dev = Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like '*Parsec Virtual Display*' -or $_.InstanceId -like 'ROOT\DISPLAY\*' }
    if ($dev) { Write-Host "[OK] Virtual display adapter present: $($dev.FriendlyName) ($($dev.Status))" -ForegroundColor Green }
    else { Write-Host "[--] No virtual display adapter found." -ForegroundColor Yellow }
    exit 0
}

if ($Action -eq 'uninstall') {
    if ($Nefcon) {
        & $Nefcon --remove-device-node --hardware-id $HardwareId --class-guid $ClassGuid | Out-Host
        Write-Host "[OK] Virtual display device node removed." -ForegroundColor Green
    } else {
        Write-Warning "nefconw.exe not found; nothing to remove."
    }
    Remove-NetFirewallRule -DisplayName 'AirScreen Extended Display (UDP)' -ErrorAction SilentlyContinue
    Remove-NetFirewallRule -DisplayName 'AirScreen Extended Display (TCP)' -ErrorAction SilentlyContinue
    exit 0
}

# ---------------------------------------------------------------- install
if (-not $Nefcon) {
    Write-Warning "nefconw.exe was not found next to AirScreen or in the Parsec VDD install directory."
} elseif (-not $VddInf) {
    Write-Warning "Signed driver package (driver\mm.inf) was not found; skipping device installation."
} else {
    Write-Host "[1/3] Removing any stale virtual display device node..."
    & $Nefcon --remove-device-node --hardware-id $HardwareId --class-guid $ClassGuid | Out-Host
    Write-Host "[2/3] Creating device node (Root\Parsec\VDA)..."
    & $Nefcon --create-device-node --class-name Display --class-guid $ClassGuid --hardware-id $HardwareId | Out-Host
    Write-Host "[3/3] Installing signed driver from $VddInf ..."
    & $Nefcon --install-driver --inf-path $VddInf | Out-Host

    Start-Sleep -Milliseconds 800
    $dev = Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like '*Parsec Virtual Display*' }
    if ($dev) {
        Write-Host "[OK] Virtual display adapter is ready: $($dev.FriendlyName) ($($dev.Status))" -ForegroundColor Green
    } else {
        Write-Warning "Device node created but the adapter did not appear yet. A reboot may be required."
    }
}

# Pre-register universal Windows virtual display resolutions (16:9 / 16:10 / 3:2)
$Modes = @(
    @{ W = 1920; H = 1080; Hz = 60 },
    @{ W = 2560; H = 1440; Hz = 60 },
    @{ W = 2560; H = 1600; Hz = 60 },
    @{ W = 1920; H = 1200; Hz = 60 },
    @{ W = 1800; H = 1200; Hz = 60 }
)

foreach ($Root in @("HKLM:\SOFTWARE\AirScreen\vdd", "HKLM:\SOFTWARE\Parsec\vdd")) {
    for ($i = 0; $i -lt $Modes.Count; $i++) {
        $SubKey = "$Root\$i"
        if (-not (Test-Path $SubKey)) {
            New-Item -Path $SubKey -Force | Out-Null
        }
        Set-ItemProperty -Path $SubKey -Name "width"  -Value $Modes[$i].W  -Type DWord
        Set-ItemProperty -Path $SubKey -Name "height" -Value $Modes[$i].H  -Type DWord
        Set-ItemProperty -Path $SubKey -Name "hz"     -Value $Modes[$i].Hz -Type DWord
    }
}
Write-Host "[OK] Provisioned universal Windows custom resolutions (1080p/2K/16:10/3:2) into registry." -ForegroundColor Green

# Open Windows Firewall ports 47890-47891 for AirScreen Discovery, Control, and Media streaming
New-NetFirewallRule -DisplayName "AirScreen Extended Display (UDP)" -Direction Inbound -Protocol UDP -LocalPort 47890-47891 -Action Allow -ErrorAction SilentlyContinue | Out-Null
New-NetFirewallRule -DisplayName "AirScreen Extended Display (TCP)" -Direction Inbound -Protocol TCP -LocalPort 47890 -Action Allow -ErrorAction SilentlyContinue | Out-Null
Write-Host "[OK] Configured Windows Defender Firewall rules for TCP/UDP 47890-47891." -ForegroundColor Green
