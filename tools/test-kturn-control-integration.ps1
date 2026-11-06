param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$ControlPort = 39240,
	[ValidateRange(1024, 65535)]
	[int]$DataPort = 39241
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "relay-tls-test-helpers.ps1")

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$kturnExecutable = Join-Path $relayDirectory "kturn.exe"
$probeExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\relay_connection_probe.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\kturn-control-$Architecture-$Configuration"
$serverOutput = Join-Path $resultDirectory "server-output.log"
$serverError = Join-Path $resultDirectory "server-error.log"
$kturnOutput = Join-Path $resultDirectory "kturn-output.log"
$kturnError = Join-Path $resultDirectory "kturn-error.log"
$testKey = "102132435465768798a9babbdcddfeef102132435465768798a9babbdcddfeef"

if (-not (Test-Path -LiteralPath $probeExecutable))
{
	throw "Relay connection probe was not built: $probeExecutable"
}
$goCommand = Get-Command go -ErrorAction Stop
New-Item -ItemType Directory -Path $resultDirectory -Force | Out-Null
$tlsMaterial = New-RDSRelayTestTlsMaterial `
	-GoExecutable $goCommand.Source `
	-RelayDirectory $relayDirectory `
	-OutputDirectory (Join-Path $resultDirectory "tls")

Push-Location $relayDirectory
try
{
	& $goCommand.Source build -o $kturnExecutable ./cmd/kturn
	if ($LASTEXITCODE -ne 0)
	{
		throw "Go kturn build failed with exit code $LASTEXITCODE."
	}
}
finally
{
	Pop-Location
}

$kturnProcess = $null
$serverProcess = $null
$previousCertificate = $env:KTURN_CONTROL_TLS_CERT
$previousPrivateKey = $env:KTURN_CONTROL_TLS_KEY
$previousFingerprint = $env:RDS_RELAY_CERT_SHA256
try
{
	$env:KTURN_CONTROL_TLS_CERT = $tlsMaterial.CertificatePath
	$env:KTURN_CONTROL_TLS_KEY = $tlsMaterial.PrivateKeyPath
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint
	$kturnProcess = Start-Process `
		-FilePath $kturnExecutable `
		-ArgumentList `
			"-control-address", "127.0.0.1:$ControlPort", `
			"-data-address", "127.0.0.1:$DataPort" `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $kturnOutput `
		-RedirectStandardError $kturnError
	Start-Sleep -Milliseconds 500
	if ($kturnProcess.HasExited)
	{
		throw "Go kturn exited before the integration test started."
	}

	$serverProcess = Start-Process `
		-FilePath $probeExecutable `
		-ArgumentList "server", "127.0.0.1", $ControlPort, $testKey `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $serverOutput `
		-RedirectStandardError $serverError
	$serverProcessHandle = $serverProcess.Handle
	Start-Sleep -Milliseconds 250
	& $probeExecutable client 127.0.0.1 $ControlPort $testKey
	if ($LASTEXITCODE -ne 0)
	{
		throw "Client kturn control probe failed with exit code $LASTEXITCODE."
	}
	if (-not $serverProcess.WaitForExit(15000))
	{
		throw "Server kturn control probe did not exit within 15 seconds."
	}
	if ($serverProcess.ExitCode -ne 0)
	{
		throw "Server kturn control probe failed with exit code $($serverProcess.ExitCode)."
	}

	Write-Host "kturn TLS control integration passed for windows-$Architecture $Configuration."
}
finally
{
	if ($serverProcess -ne $null -and -not $serverProcess.HasExited)
	{
		Stop-Process -Id $serverProcess.Id -Force
	}
	if ($kturnProcess -ne $null -and -not $kturnProcess.HasExited)
	{
		Stop-Process -Id $kturnProcess.Id -Force
	}
	Restore-RDSEnvironmentVariable -Name "KTURN_CONTROL_TLS_CERT" -Value $previousCertificate
	Restore-RDSEnvironmentVariable -Name "KTURN_CONTROL_TLS_KEY" -Value $previousPrivateKey
	Restore-RDSEnvironmentVariable -Name "RDS_RELAY_CERT_SHA256" -Value $previousFingerprint
}
