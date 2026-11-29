#requires -Version 5.1
[CmdletBinding()]
param(
    [switch]$PrepareOnly,
    [switch]$UpdateTools,
    [ValidateRange(1, 256)][int]$Jobs = 4
)

. (Join-Path $PSScriptRoot '../build_windows.ps1') -PrepareOnly:$PrepareOnly -UpdateTools:$UpdateTools -Jobs $Jobs
try {
    $repository = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
    Invoke-WindowsBuild -Repository $repository -GuiOnly -PrepareOnly:$PrepareOnly -UpdateTools:$UpdateTools -Jobs $Jobs
} catch {
    Write-Host "[ERROR] $($_.Exception.Message)" -ForegroundColor Red
    Write-Host '[ERROR] See build_windows_setup.log and build_chatgui.log for details.'
    exit 1
}
