#Requires -Version 5.1
# Allows the RTLA discovery UDP port for all applications, without opening audio ports.
[CmdletBinding(SupportsShouldProcess)]
param(
    [ValidateNotNullOrEmpty()][string[]]$RemoteAddress = @('LocalSubnet')
)

$ErrorActionPreference = 'Stop'
if ($env:OS -ne 'Windows_NT') { throw 'This script configures Windows Firewall and must run on Windows.' }
$port = 45551 # tools/rtla/protocol.h: discoveryPort
$name = 'RTLA-Discovery-In'
$scope = "inbound UDP $port from $($RemoteAddress -join ', ')"
if (-not $PSCmdlet.ShouldProcess($name, "Allow $scope for all applications")) { return }

$principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { throw 'Run this script from an elevated PowerShell.' }

$rule = @{
    Name = $name; PolicyStore = 'PersistentStore'; Program = 'Any'; Profile = 'Any'; Enabled = 'True'
    Direction = 'Inbound'; Action = 'Allow'; Protocol = 'UDP'; LocalPort = $port; RemoteAddress = $RemoteAddress
}
if (Get-NetFirewallRule -Name $name -PolicyStore $rule.PolicyStore -ErrorAction SilentlyContinue) {
    Set-NetFirewallRule @rule
    $result = 'Updated'
} else {
    New-NetFirewallRule @rule -DisplayName "RTLA discovery (UDP $port)" | Out-Null
    $result = 'Added'
}
Write-Host "$result $name for all applications ($scope)."
