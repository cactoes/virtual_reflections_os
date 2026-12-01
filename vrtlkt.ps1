#==========================================
## @file       vrtlkt.ps1
## @brief      toolkit for building & starting the os
## @copyright  Blackline Technologies Ltd.
#==========================================

# startup commands
param (
    [ValidateSet("install", "build", "run", "clean", "genid")]
    [string]$Tool,
    [switch]$Debug,
    [switch]$NoWelcomeMessage,
    [switch]$Regen
)

# functions
function Install-DockerEnvironment {
    docker build . -t virtual_reflections_os_buildenv
}

function Start-DockerEnvironment {
    docker run --name VirtualReflectionsOS --rm -v "${PWD}:/root/env" -e GIT_COMMIT_HASH=$git_commit_hash -e WINDOWS_PATH="${PWD}" virtual_reflections_os_buildenv
}

function Start-GenerateBootId {
    $bootDir = "iso\boot"
    $liveFile = Join-Path $bootDir "LIVEMEDIA"
    $grubCfg = Join-Path $bootDir "grub\grub.cfg"

    if (-not (Test-Path $bootDir)) {
        New-Item -Path $bootDir -ItemType Directory -Force | Out-Null
    }

    if ((Test-Path $liveFile) -and -not $Regen) {
        $bootId = (Get-Content $liveFile -Raw).Trim()
        Write-Host "Reusing: $bootId"
    } else {
        $bootId = [guid]::NewGuid().ToString("N")
        Write-Host "Generated: $bootId"
    }

    Set-Content -Path $liveFile -Value $bootId -NoNewline

    if (Test-Path $grubCfg) {
        (Get-Content $grubCfg -Raw) -replace 'root=[a-fA-F0-9]+', "root=$bootId" |
            Set-Content -Path $grubCfg -NoNewline
    } else {
        Write-Warning "grub.cfg not found at $grubCfg, skipping root= patch."
    }
}

function Start-QEMU {
    $argument_list = @(
        "-boot", "d",
        "-machine", "pc",
        "-m", "$($config["qemu_system_memory"])"
        "-smp", "$($config["qemu_system_cores"])"
    )

    # if ($config["qemu_use_uefi"]) {
    #     $argument_list += @("bios", "OVMF.fd")
    # }

    #  $argument_list += @(
    #     "-drive", "if=pflash,format=raw,readonly=on,file=OVMF_CODE.fd",
    #     "-drive", "if=pflash,format=raw,file=OVMF_VARS.fd"
    # )

    if ($config["qemu_enable_ahci"]) {
        $argument_list += @("-device", "ahci,id=ahci")
    }

    if ($config["qemu_enable_nvme"]) {
        $argument_list += @("-device", "nvme,id=nvme,serial=QMNVME0001")
    }

    if ($config["qemu_enable_serial_io"]) {
        $argument_list += @("-serial", "stdio")
    }

    if ($config["qemu_enable_vhd"]) {
        $argument_list += @("-drive", "format=raw,file=""$($config["qemu_path_vhd"])"",id=disk,if=none")

        if ($config["qemu_attack_vhd_target"] -eq "ahci") {
            $argument_list += @("-device", "ide-hd,drive=disk,bus=ahci.0")
        } elseif ($config["qemu_attack_vhd_target"] -eq "nvme") {
            $argument_list += @("-device", "nvme-ns,drive=disk,bus=nvme")
        } elseif ($config["qemu_attack_vhd_target"] -in @("usb3")) {
            $argument_list += @("-device", "qemu-xhci,id=xhci")
            $argument_list += @("-device", "usb-storage,id=usb_disk,drive=disk,bus=xhci.0,port=1")
        }
    }

    if ($config["qemu_enable_iso"]) {
        $argument_list += @(
            "-drive", "id=cdrom,if=none,media=cdrom,file=""$($config["qemu_path_iso"])""",
            "-device", "ide-cd,drive=cdrom,bus=ide.0"
        )
    }

    if ($config["qemu_enable_networking"]) {
        if ($config["qemu_enable_networking_type"] -eq "tap") {
            $argument_list += @(
                "-netdev", "tap,id=net0,ifname=tap0,script=no,downscript=no"
            )
        }
        
        if ($config["qemu_enable_networking_type"] -eq "nat") {
            $argument_list += @(
                "-netdev", "user,id=net0"
            )
        }

        if ($config["qemu_enable_net_dump"]) {
            $argument_list += @(
                "-object", "filter-dump,id=dump0,netdev=net0,file=""$($config["qemu_network_dump_file_path"])"""
            )
        }

        $argument_list += @(
            "-device", "$($config["qemu_network_card"]),netdev=net0,mac=$($config["qemu_mac"])"
        )
    }

    if ($Debug -or $config["qemu_force_debug"]) {
        $argument_list += @(
            "-S",
            "-gdb", "tcp::1234",
            "-no-reboot"
        )
    }

    $label = if ($Debug -or $config["qemu_force_debug"]) { "DEBUG" } else { "DEFAULT" }
    Write-Host "Mode: $label"
    Write-Host "Args: $($argument_list -join ' ')"
    Write-Host ""

    qemu-system-x86_64.exe @argument_list
}

function Start-CleanBuildEnvironment {
    Remove-Item -Path "build" -Recurse -Force
    New-Item -Path "build" -ItemType Directory | Out-Null
}

function Read-ConfFile {
    $config = @{}

    $path = "vrtlkt.conf"
    if (-not (Test-Path $path)) {
        Write-Error "Config not found."
        exit 1
    }

    Get-Content $path  | ForEach-Object {
        $line = $_.Trim()

        if ([string]::IsNullOrWhiteSpace($line)) { return }

        if ($line -match '^[#;]') { return }

        if ($line -match '^(.*?)\s*=\s*(.*)$') {
            $key = $matches[1].Trim()
            $value = $matches[2].Trim() -replace '^"(.*)"$', '$1'

            if ($value -match '^(true|false)$') {
                $value = [bool]::Parse($value)
            } elseif ($value -match '^\d+$') {
                $value = [int]$value
            }

            $config[$key] = $value
        }
    }

    return $config
}

# global variables
$git_commit_hash = git rev-parse --short HEAD
$config = Read-ConfFile
# $timestamp = Get-Date -Format "HH:mm:ss"

# welcome message
if (-not $NoWelcomeMessage) {
    Write-Host "VirtualReflectionsOS Toolkit [v1:$git_commit_hash]"
    Write-Host "Copyright (C) Blackline Technologies Ltd."
    Write-Host ""
}

switch ($Tool) {
    "install" {
        Write-Host "Installing docker build environment ..."
        Install-DockerEnvironment
    }

    "build" {
        Write-Host "Building project ..."
        Start-DockerEnvironment
    }

    "run" {
        Write-Host "Starting QEMU ..."
        Start-QEMU
    }

    "clean" {
        Write-Host "Cleaning build environment ..."
        Start-CleanBuildEnvironment
    }

    "genid" {
        Write-Host "Generating boot ID ..."
        Start-GenerateBootId
    }

    default {
        Write-Host "Invalid tool."
        exit -1
    }
}

# program exit
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

exit 0