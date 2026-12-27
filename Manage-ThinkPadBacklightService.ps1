#Requires -Version 5.1
<#
.SYNOPSIS
    Builds, installs, reloads, inspects, or uninstalls the ThinkPad Auto Keyboard Backlight Windows Service.
.PARAMETER Action
    Install   - Builds if needed, installs/updates and starts ThinkPadBacklightSvc (preserves existing config.ini).
    Uninstall - Stops and deletes ThinkPadBacklightSvc (pass -PurgeFiles to also remove installed files).
    Rebuild   - Recompiles thinkpad_backlight_svc.exe from thinkpad_backlight_svc.c (supports zig cc, gcc, or clang).
    Reload    - Signals the running service to reload config.ini immediately without restarting.
    Status    - Prints service status, live hardware/session/config readout, and recent log entries.
.PARAMETER InstallDir
    Target installation directory for the service binary and support files. Defaults to C:\ProgramData\ThinkPadBacklight.
.PARAMETER PurgeFiles
    When used with -Action Uninstall, deletes service files, config.ini, and logs from InstallDir.
#>
[CmdletBinding()]
param(
    [ValidateSet('Install', 'Uninstall', 'Rebuild', 'Reload', 'Status')]
    [string]$Action = 'Status',

    [string]$InstallDir = 'C:\ProgramData\ThinkPadBacklight',

    [switch]$PurgeFiles
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($InstallDir -match '^\\\\') {
    throw "Refusing to use UNC or device path '$InstallDir' as -InstallDir. Specify a local directory (e.g., C:\ProgramData\ThinkPadBacklight)."
}
$InstallDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($InstallDir).TrimEnd('\')

$ServiceName = 'ThinkPadBacklightSvc'
$ServiceDisplayName = 'ThinkPad Auto Keyboard Backlight'
$ServiceDescription = 'Event-driven service controlling ThinkPad keyboard backlight via \\.\IBMPmDrv on AC/battery, display power, session lock/unlock, and boot/wake transitions.'

$SourceDir = $PSScriptRoot
$LocalSource = Join-Path $SourceDir 'thinkpad_backlight_svc.c'
$LocalExe = Join-Path $SourceDir 'thinkpad_backlight_svc.exe'
$LocalExampleConfig = Join-Path $SourceDir 'config.example.ini'
$LocalUserConfig = Join-Path $SourceDir 'config.ini'

function Assert-Elevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw "Action '$Action' requires an elevated PowerShell prompt (Run as Administrator)."
    }
}

function Find-Compiler {
    $zig = Get-Command 'zig' -CommandType Application -ErrorAction SilentlyContinue
    if ($zig) {
        return [PSCustomObject]@{ Kind = 'zig'; Path = $zig.Source }
    }

    if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $wingetRoot = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Packages'
        if (Test-Path -LiteralPath $wingetRoot) {
            $zigDirs = Get-ChildItem -LiteralPath $wingetRoot -Directory -Filter 'zig.*' -ErrorAction SilentlyContinue
            foreach ($dir in $zigDirs) {
                $zigPkg = Get-ChildItem -LiteralPath $dir.FullName -Filter 'zig.exe' -Recurse -ErrorAction SilentlyContinue |
                    Select-Object -First 1 -ExpandProperty FullName
                if ($zigPkg) {
                    return [PSCustomObject]@{ Kind = 'zig'; Path = $zigPkg }
                }
            }
        }
    }

    foreach ($ccName in @('clang', 'gcc')) {
        $cc = Get-Command $ccName -CommandType Application -ErrorAction SilentlyContinue
        if ($cc) {
            return [PSCustomObject]@{ Kind = $ccName; Path = $cc.Source }
        }
    }

    throw 'No supported C compiler found (install Zig, Clang, or MinGW GCC on PATH).'
}

function Test-BuildNeeded {
    if (-not (Test-Path -LiteralPath $LocalExe)) {
        return $true
    }
    if (-not (Test-Path -LiteralPath $LocalSource)) {
        return $false
    }
    return (Get-Item -LiteralPath $LocalSource).LastWriteTimeUtc -gt (Get-Item -LiteralPath $LocalExe).LastWriteTimeUtc
}

function Invoke-Build {
    if (-not (Test-Path -LiteralPath $LocalSource)) {
        throw "Source file not found: $LocalSource"
    }

    $compiler = Find-Compiler
    Write-Host "Compiling thinkpad_backlight_svc.c with $($compiler.Path)..."

    $commonFlags = @('-std=c11', '-O2', '-Wall', '-Wextra', '-Werror')
    $libs = @('-lwtsapi32', '-ladvapi32', '-luser32', '-lshell32', '-lkernel32')

    if ($compiler.Kind -eq 'zig') {
        & $compiler.Path cc @commonFlags -s -target x86_64-windows-gnu $LocalSource -o $LocalExe @libs
    } elseif ($compiler.Kind -eq 'gcc') {
        & $compiler.Path @commonFlags -s $LocalSource -o $LocalExe @libs
    } else {
        & $compiler.Path @commonFlags $LocalSource -o $LocalExe @libs
    }

    if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $LocalExe)) {
        throw "Compilation failed with exit code $LASTEXITCODE."
    }

    $size = (Get-Item -LiteralPath $LocalExe).Length
    Write-Host "Built $LocalExe ($size bytes)."
}

function Invoke-Sc {
    param([Parameter(Mandatory)][string]$Arguments)

    $psi = [System.Diagnostics.ProcessStartInfo]::new('sc.exe')
    $psi.Arguments = $Arguments
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true

    $proc = [System.Diagnostics.Process]::Start($psi)
    $stdout = $proc.StandardOutput.ReadToEnd()
    $stderr = $proc.StandardError.ReadToEnd()
    $proc.WaitForExit()

    if ($proc.ExitCode -ne 0) {
        $detail = ($stdout + ' ' + $stderr).Trim()
        throw "sc.exe $Arguments failed with exit code $($proc.ExitCode): $detail"
    }
}

function Assert-SafeInstallDirectory {
    param([Parameter(Mandatory)][string]$Path)

    if ($Path -match '^\\\\') {
        throw "Refusing to use UNC or device path '$Path' as -InstallDir. Specify a local directory (e.g., C:\ProgramData\ThinkPadBacklight)."
    }

    $fullPath = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
    $usersParent = if ($env:USERPROFILE) { Split-Path -Path $env:USERPROFILE -Parent } else { $null }
    $protectedRoots = @(
        $env:SystemDrive,
        $env:SystemRoot,
        $env:ProgramData,
        $env:ProgramFiles,
        ${env:ProgramFiles(x86)},
        $env:USERPROFILE,
        $usersParent
    ) | Where-Object { $_ } | ForEach-Object { [System.IO.Path]::GetFullPath($_).TrimEnd('\') }

    if (($fullPath.Length -le 3) -or ($protectedRoots -icontains $fullPath)) {
        throw "Refusing to use top-level system directory '$fullPath' as -InstallDir. Specify a dedicated subdirectory (e.g., C:\ProgramData\ThinkPadBacklight)."
    }

    # Walk ancestor directories to ensure no parent component is a reparse point (junction/symlink)
    $cursor = Split-Path -Path $fullPath -Parent
    while ($cursor -and $cursor.Length -gt 3) {
        if (Test-Path -LiteralPath $cursor) {
            $ancestorItem = Get-Item -LiteralPath $cursor -Force
            if (($ancestorItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw "Refusing to use install path with reparse point ancestor '$cursor'."
            }
        }
        $nextCursor = Split-Path -Path $cursor -Parent
        if ($nextCursor -eq $cursor) { break }
        $cursor = $nextCursor
    }

    if (Test-Path -LiteralPath $fullPath) {
        $dirItem = Get-Item -LiteralPath $fullPath -Force
        if (-not $dirItem.PSIsContainer) {
            throw "Refusing to use existing file '$fullPath' as -InstallDir."
        }
        if (($dirItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing to use reparse point (symlink/junction) '$fullPath' as -InstallDir."
        }
        # Fail closed on access errors so unreadable subdirectories cannot hide nested symlinks
        foreach ($child in (Get-ChildItem -LiteralPath $fullPath -Force -Recurse -ErrorAction Stop)) {
            if (($child.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                throw "Refusing to modify directory containing reparse point '$($child.FullName)'."
            }
        }
    }
}

function Lock-InstallDirectoryAcl {
    param([Parameter(Mandatory)][string]$Path)

    $fullPath = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
    & takeown.exe /F $fullPath /R /A /SKIPSL | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "takeown.exe failed on '$fullPath' with exit code $LASTEXITCODE."
    }

    $systemSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-18')
    $adminsSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
    $usersSid  = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-545')

    $inherit = [System.Security.AccessControl.InheritanceFlags]'ContainerInherit, ObjectInherit'
    $prop    = [System.Security.AccessControl.PropagationFlags]::None
    $allow   = [System.Security.AccessControl.AccessControlType]::Allow

    $dirAcl = [System.Security.AccessControl.DirectorySecurity]::new()
    $dirAcl.SetOwner($adminsSid)
    $dirAcl.SetAccessRuleProtection($true, $false)
    $dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new(
        $systemSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, $prop, $allow))
    $dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new(
        $adminsSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, $prop, $allow))
    $dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new(
        $usersSid, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute, $inherit, $prop, $allow))
    Set-Acl -LiteralPath $fullPath -AclObject $dirAcl

    foreach ($child in (Get-ChildItem -LiteralPath $fullPath -Force -Recurse)) {
        $childAcl = if ($child.PSIsContainer) {
            [System.Security.AccessControl.DirectorySecurity]::new()
        } else {
            [System.Security.AccessControl.FileSecurity]::new()
        }
        $childAcl.SetOwner($adminsSid)
        $childAcl.SetAccessRuleProtection($false, $false)
        Set-Acl -LiteralPath $child.FullName -AclObject $childAcl
    }
}

function Stop-AndRemoveService {
    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    if (-not $svc) {
        Write-Host "Service '$ServiceName' is not installed."
        return
    }

    if ($svc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Stopped) {
        Write-Host "Stopping '$ServiceName'..."
        Stop-Service -Name $ServiceName -Force -ErrorAction Stop
        $svc.WaitForStatus([System.ServiceProcess.ServiceControllerStatus]::Stopped, [TimeSpan]::FromSeconds(10))
    }

    Write-Host "Deleting '$ServiceName'..."
    Invoke-Sc -Arguments "delete $ServiceName"
}

function Resolve-TargetExe {
    $installedExe = Join-Path $InstallDir 'thinkpad_backlight_svc.exe'
    if (Test-Path -LiteralPath $installedExe -ErrorAction SilentlyContinue) {
        return $installedExe
    }
    return $LocalExe
}

switch ($Action) {
    'Rebuild' {
        $installedExeNorm = [System.IO.Path]::GetFullPath((Join-Path $InstallDir 'thinkpad_backlight_svc.exe'))
        $localExeNorm = [System.IO.Path]::GetFullPath($LocalExe)
        $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
        $restartLiveService = ($svc -and $svc.Status -eq [System.ServiceProcess.ServiceControllerStatus]::Running -and ($installedExeNorm -ieq $localExeNorm))

        if ($restartLiveService) {
            Assert-Elevated
            Write-Host "Stopping '$ServiceName' before rebuilding in place..."
            Stop-Service -Name $ServiceName -Force -ErrorAction Stop
            $svc.WaitForStatus([System.ServiceProcess.ServiceControllerStatus]::Stopped, [TimeSpan]::FromSeconds(10))
        }

        Invoke-Build

        if ($restartLiveService) {
            Write-Host "Starting '$ServiceName'..."
            Start-Service -Name $ServiceName -ErrorAction Stop
        }
    }

    'Install' {
        Assert-Elevated
        Assert-SafeInstallDirectory -Path $InstallDir

        $installedExe = Join-Path $InstallDir 'thinkpad_backlight_svc.exe'
        $srcNorm = [System.IO.Path]::GetFullPath($SourceDir).TrimEnd('\')
        $dstNorm = [System.IO.Path]::GetFullPath($InstallDir).TrimEnd('\')

        # Build before stopping the live service when building from a separate source folder
        if (($srcNorm -ne $dstNorm) -and (Test-BuildNeeded)) {
            Invoke-Build
        }

        $existingSvc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
        if ($existingSvc -and $existingSvc.Status -ne [System.ServiceProcess.ServiceControllerStatus]::Stopped) {
            Write-Host "Stopping existing '$ServiceName'..."
            Stop-Service -Name $ServiceName -Force -ErrorAction Stop
            $existingSvc.WaitForStatus([System.ServiceProcess.ServiceControllerStatus]::Stopped, [TimeSpan]::FromSeconds(10))
        }

        if (($srcNorm -eq $dstNorm) -and (Test-BuildNeeded)) {
            Invoke-Build
        }

        # Re-verify and lock immediately before copying files to close TOCTOU windows
        Assert-SafeInstallDirectory -Path $InstallDir
        if (-not (Test-Path -LiteralPath $InstallDir)) {
            New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null
        }
        Lock-InstallDirectoryAcl -Path $InstallDir
        Assert-SafeInstallDirectory -Path $InstallDir

        $unexpectedDlls = @(Get-ChildItem -LiteralPath $InstallDir -Filter '*.dll' -Recurse -Force -ErrorAction Stop)
        if ($unexpectedDlls.Count -gt 0) {
            throw "Refusing to install/start SYSTEM service with unexpected DLL(s) present in '$InstallDir': $($unexpectedDlls.FullName -join ', ')"
        }

        if ($srcNorm -ne $dstNorm) {
            Copy-Item -LiteralPath $LocalExe -Destination $installedExe -Force
            if (Test-Path -LiteralPath $LocalSource) {
                Copy-Item -LiteralPath $LocalSource -Destination (Join-Path $InstallDir 'thinkpad_backlight_svc.c') -Force
            }
            Copy-Item -LiteralPath $PSCommandPath -Destination (Join-Path $InstallDir 'Manage-ThinkPadBacklightService.ps1') -Force
            if (Test-Path -LiteralPath $LocalExampleConfig) {
                Copy-Item -LiteralPath $LocalExampleConfig -Destination (Join-Path $InstallDir 'config.example.ini') -Force
            }
            # Seed config.ini once if provided alongside installer and not already present at destination
            $installedUserConfig = Join-Path $InstallDir 'config.ini'
            if ((Test-Path -LiteralPath $LocalUserConfig) -and -not (Test-Path -LiteralPath $installedUserConfig)) {
                Copy-Item -LiteralPath $LocalUserConfig -Destination $installedUserConfig
            }
        }

        Unblock-File -LiteralPath $installedExe, (Join-Path $InstallDir 'Manage-ThinkPadBacklightService.ps1') -ErrorAction SilentlyContinue

        if (-not $existingSvc) {
            New-Service -Name $ServiceName `
                -BinaryPathName "`"$installedExe`"" `
                -DisplayName $ServiceDisplayName `
                -Description $ServiceDescription `
                -StartupType Automatic | Out-Null
        } else {
            Invoke-Sc -Arguments "config $ServiceName binPath= `"\`"$installedExe\`"`" start= auto DisplayName= `"$ServiceDisplayName`""
            Invoke-Sc -Arguments "description $ServiceName `"$ServiceDescription`""
        }

        Invoke-Sc -Arguments "failure $ServiceName reset= 86400 actions= restart/5000/restart/5000/restart/5000"

        Write-Host "Starting '$ServiceName'..."
        Start-Service -Name $ServiceName -ErrorAction Stop
        Start-Sleep -Milliseconds 400

        & $installedExe --status
    }

    'Reload' {
        Assert-Elevated
        $targetExe = Resolve-TargetExe
        if (-not (Test-Path -LiteralPath $targetExe)) {
            throw "Executable not found: $targetExe"
        }
        & $targetExe --reload
        if ($LASTEXITCODE -ne 0) {
            exit $LASTEXITCODE
        }
        Start-Sleep -Milliseconds 250
        & $targetExe --status
    }

    'Uninstall' {
        Assert-Elevated
        if ($PurgeFiles) {
            Assert-SafeInstallDirectory -Path $InstallDir
        }
        Stop-AndRemoveService

        if ($PurgeFiles -and (Test-Path -LiteralPath $InstallDir)) {
            $artifacts = @(
                'thinkpad_backlight_svc.exe',
                'thinkpad_backlight_svc.c',
                'Manage-ThinkPadBacklightService.ps1',
                'config.example.ini',
                'config.ini',
                'ThinkPadBacklightSvc.log',
                'ThinkPadBacklightSvc.old.log'
            )
            foreach ($name in $artifacts) {
                $path = Join-Path $InstallDir $name
                if (Test-Path -LiteralPath $path) {
                    Remove-Item -LiteralPath $path -Force
                    Write-Host "Removed $path"
                }
            }
            $remaining = Get-ChildItem -LiteralPath $InstallDir -Force -ErrorAction SilentlyContinue
            if (-not $remaining) {
                try {
                    Remove-Item -LiteralPath $InstallDir -Force
                    Write-Host "Removed empty directory $InstallDir"
                } catch {
                    Write-Warning "Could not remove empty directory '$InstallDir' (it may be your current working directory): $($_.Exception.Message)"
                }
            }
        }
    }

    'Status' {
        $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
        if ($svc) {
            $svc | Select-Object Name, DisplayName, Status, StartType | Format-Table -AutoSize | Out-Host
        }

        $targetExe = Resolve-TargetExe
        if (Test-Path -LiteralPath $targetExe) {
            & $targetExe --status
        }

        $logFile = Join-Path $InstallDir 'ThinkPadBacklightSvc.log'
        if (Test-Path -LiteralPath $logFile -ErrorAction SilentlyContinue) {
            Write-Host "`n--- Recent Log ($logFile) ---"
            Get-Content -LiteralPath $logFile -Tail 15
        }
    }
}
