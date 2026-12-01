param(
	[string]$RemoteDebuggerPath = "",
	[string]$TargetHost = "",
	[ValidateRange(1, 65535)]
	[int]$Port = 4026,
	[switch]$SkipDebuggerCheck
)

$ErrorActionPreference = "Stop"

function Get-PeArchitecture([string]$Path)
{
	$stream = [System.IO.File]::OpenRead($Path)
	try
	{
		$reader = New-Object System.IO.BinaryReader($stream)
		if ($stream.Length -lt 64 -or $reader.ReadUInt16() -ne 0x5a4d)
		{
			throw "The selected file has no valid DOS header."
		}
		$stream.Position = 60
		$peOffset = $reader.ReadUInt32()
		if ($peOffset -lt 64 -or $peOffset -gt $stream.Length - 6)
		{
			throw "The selected file has no valid PE header."
		}
		$stream.Position = $peOffset
		if ($reader.ReadUInt32() -ne 0x00004550)
		{
			throw "The selected file has no valid PE signature."
		}
		switch ($reader.ReadUInt16())
		{
			0x014c { return "x86" }
			0x8664 { return "x64" }
			0xaa64 { return "arm64" }
			default { throw "The selected executable has an unsupported machine type." }
		}
	}
	finally
	{
		$stream.Dispose()
	}
}

Write-Host "OS version: $([Environment]::OSVersion.VersionString)"
$systemMachine = if ($env:PROCESSOR_ARCHITEW6432) { $env:PROCESSOR_ARCHITEW6432 } else { $env:PROCESSOR_ARCHITECTURE }
$architecture = switch ($systemMachine)
{
	"AMD64" { "x64" }
	"x86" { "x86" }
	"ARM64" { "arm64" }
	default { "unknown" }
}
Write-Host "Remote Tools architecture: $architecture"
Write-Host "Current user: $([Environment]::UserName)"

if (-not $SkipDebuggerCheck)
{
	if ($architecture -eq "unknown")
	{
		throw "The Windows architecture could not be determined."
	}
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
	$RemoteDebuggerPath = (Get-Item -LiteralPath $RemoteDebuggerPath).FullName
	$binaryArchitecture = Get-PeArchitecture $RemoteDebuggerPath
	if ($binaryArchitecture -ne $architecture)
	{
		throw "Remote Debugger architecture is $binaryArchitecture. This system requires the $architecture Remote Tools."
	}
	$version = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($RemoteDebuggerPath)
	$signature = Get-AuthenticodeSignature -LiteralPath $RemoteDebuggerPath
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
