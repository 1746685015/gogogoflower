param(
	[string]$RemoteDebuggerPath = "",
	[string]$TargetHost = "",
	[ValidateRange(1, 65535)]
	[int]$Port = 4026,
	[switch]$SkipDebuggerCheck
)

$ErrorActionPreference = "Stop"

Write-Host "OS version: $([Environment]::OSVersion.VersionString)"
Write-Host "64-bit OS: $([Environment]::Is64BitOperatingSystem)"
Write-Host "Current user: $([Environment]::UserName)"

if (-not $SkipDebuggerCheck)
{
	if ([string]::IsNullOrWhiteSpace($RemoteDebuggerPath))
	{
		$candidates = @(
			"$env:ProgramFiles\Microsoft Visual Studio\2022\Community\Common7\IDE\Remote Debugger\x64\msvsmon.exe",
			"$env:ProgramFiles\Microsoft Visual Studio\2022\Professional\Common7\IDE\Remote Debugger\x64\msvsmon.exe",
			"$env:ProgramFiles\Microsoft Visual Studio\2022\Enterprise\Common7\IDE\Remote Debugger\x64\msvsmon.exe",
			"${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\Remote Debugger\x64\msvsmon.exe"
		)
		$RemoteDebuggerPath = $candidates | Where-Object {
			-not [string]::IsNullOrWhiteSpace($_) -and (Test-Path -LiteralPath $_ -PathType Leaf)
		} | Select-Object -First 1
	}
	if ([string]::IsNullOrWhiteSpace($RemoteDebuggerPath) -or
		-not (Test-Path -LiteralPath $RemoteDebuggerPath -PathType Leaf))
	{
		throw "msvsmon.exe was not found. Install matching Microsoft Remote Tools or pass -RemoteDebuggerPath."
	}
	$version = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($RemoteDebuggerPath)
	Write-Host "Remote debugger: $RemoteDebuggerPath"
	Write-Host "Remote debugger version: $($version.FileVersion)"
}

if (-not [string]::IsNullOrWhiteSpace($TargetHost))
{
	$result = Test-NetConnection -ComputerName $TargetHost -Port $Port -WarningAction SilentlyContinue
	Write-Host "Target: $TargetHost`:$Port TCP reachable=$($result.TcpTestSucceeded)"
	if (-not $result.TcpTestSucceeded)
	{
		throw "The configured remote-debug endpoint is not reachable. Check version, authentication, and firewall scope."
	}
}

Write-Host "Prerequisite check completed. This does not prove attach/breakpoint/single-step success."
