param(
	[string]$RemoteDebuggerPath = "",
	[string]$TargetHost = "",
	[ValidateRange(1, 65535)]
	[int]$Port = 4026,
	[switch]$SkipDebuggerCheck
)

$ErrorActionPreference = "Stop"

Write-Host "OS version: $([Environment]::OSVersion.VersionString)"
$is64Bit = [IntPtr]::Size -eq 8 -or [bool]$env:PROCESSOR_ARCHITEW6432
$architecture = if ($is64Bit) { "x64" } else { "x86" }
Write-Host "Remote Tools architecture: $architecture"
Write-Host "Current user: $([Environment]::UserName)"

if (-not $SkipDebuggerCheck)
{
	if ($RemoteDebuggerPath -notmatch "\S")
	{
		$candidates = foreach ($programFiles in @($env:ProgramW6432, $env:ProgramFiles, ${env:ProgramFiles(x86)}))
		{
			if ($programFiles)
			{
				foreach ($edition in "Community", "Professional", "Enterprise")
				{
					Join-Path $programFiles "Microsoft Visual Studio\2022\$edition\Common7\IDE\Remote Debugger\$architecture\msvsmon.exe"
				}
				Join-Path $programFiles "Microsoft Visual Studio 17.0\Common7\IDE\Remote Debugger\$architecture\msvsmon.exe"
			}
		}
		$RemoteDebuggerPath = $candidates | Where-Object {
			Test-Path -LiteralPath $_ -PathType Leaf
		} | Select-Object -First 1
	}
	if ($RemoteDebuggerPath -notmatch "\S" -or
		-not (Test-Path -LiteralPath $RemoteDebuggerPath -PathType Leaf))
	{
		throw "msvsmon.exe was not found. Install matching Microsoft Remote Tools or pass -RemoteDebuggerPath."
	}
	$version = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($RemoteDebuggerPath)
	$signature = Get-AuthenticodeSignature -FilePath $RemoteDebuggerPath
	if ($version.OriginalFilename -ne "msvsmon.exe" -or $signature.Status -ne "Valid" -or
		$signature.SignerCertificate.GetNameInfo([System.Security.Cryptography.X509Certificates.X509NameType]::SimpleName, $false) -ne "Microsoft Corporation")
	{
		throw "The selected file is not a trusted Microsoft Remote Debugger."
	}
	Write-Host "Remote debugger: $RemoteDebuggerPath"
	Write-Host "Remote debugger version: $($version.FileVersion)"
}

if ($TargetHost -match "\S")
{
	$client = New-Object System.Net.Sockets.TcpClient
	$wait = $null
	try
	{
		$attempt = $client.BeginConnect($TargetHost, $Port, $null, $null)
		$wait = $attempt.AsyncWaitHandle
		if (-not $wait.WaitOne(4000, $false))
		{
			throw "Connection timed out."
		}
		$client.EndConnect($attempt)
		Write-Host "Target: $TargetHost`:$Port TCP reachable=True"
	}
	catch
	{
		throw "The configured remote-debug endpoint $TargetHost`:$Port is not reachable. $($_.Exception.Message)"
	}
	finally
	{
		$client.Close()
		if ($wait -ne $null)
		{
			$wait.Close()
		}
	}
}

Write-Host "Prerequisite check completed. This does not prove attach/breakpoint/single-step success."
