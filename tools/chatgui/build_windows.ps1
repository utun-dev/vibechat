#requires -Version 5.1
[CmdletBinding()]
param(
    [switch]$PrepareOnly,
    [switch]$UpdateTools,
    [switch]$Tests,
    [ValidateSet('off','compact','quality')][string]$Pose = 'off',
    [ValidateRange(1, 256)][int]$Jobs
)

$buildJobs = $Jobs
$buildTests = $Tests
$buildPose = $Pose.ToLowerInvariant()
. (Join-Path $PSScriptRoot '../build_windows.ps1') -PrepareOnly:$PrepareOnly -UpdateTools:$UpdateTools
try {
    $repository = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
    Invoke-WindowsBuild -Repository $repository -GuiOnly -GuiPose $buildPose -GuiTests:$buildTests -PrepareOnly:$PrepareOnly -UpdateTools:$UpdateTools -Jobs $buildJobs
} catch {
    Write-Host "[ERROR] $($_.Exception.Message)" -ForegroundColor Red
    Write-Host '[ERROR] See build_windows_setup.log and build_chatgui.log for details.'
    exit 1
}
