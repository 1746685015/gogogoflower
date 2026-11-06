param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39200
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "relay-tls-test-helpers.ps1")

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$relayExecutable = Join-Path $relayDirectory "relay.exe"
$probeExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\rdp_transport_probe.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\rdp-transport"
$serverOutput = Join-Path $resultDirectory "server-output.log"
$serverError = Join-Path $resultDirectory "server-error.log"
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$testKey = "2031425364758697a8b9cadbecfd0e1f2031425364758697a8b9cadbecfd0e1f"

if (-not (Test-Path -LiteralPath $probeExecutable))
{
	throw "RDP transport probe was not built: $probeExecutable"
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
	& $goCommand.Source build -o $relayExecutable ./cmd/relay
	if ($LASTEXITCODE -ne 0)
	{
		throw "Go Relay build failed with exit code $LASTEXITCODE."
	}
}
finally
{
	Pop-Location
}

$relayProcess = $null
$serverProcess = $null
$previousRelayCertificate = $env:RELAY_TLS_CERT
$previousRelayPrivateKey = $env:RELAY_TLS_KEY
$previousRelayFingerprint = $env:RDS_RELAY_CERT_SHA256
try
{
	$env:RELAY_TLS_CERT = $tlsMaterial.CertificatePath
	$env:RELAY_TLS_KEY = $tlsMaterial.PrivateKeyPath
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint
	$relayProcess = Start-Process `
		-FilePath $relayExecutable `
		-ArgumentList "-address", "127.0.0.1:$Port", "-pair-timeout", "30s" `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $relayOutput `
		-RedirectStandardError $relayError
	Start-Sleep -Milliseconds 500
	if ($relayProcess.HasExited)
	{
		throw "Go Relay exited before the RDP transport test started."
	}

	$serverProcess = Start-Process `
		-FilePath $probeExecutable `
		-ArgumentList "server", "127.0.0.1", $Port, $testKey `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $serverOutput `
		-RedirectStandardError $serverError
	$serverProcessHandle = $serverProcess.Handle
	Start-Sleep -Milliseconds 500

	& $probeExecutable client 127.0.0.1 $Port $testKey
	if ($LASTEXITCODE -ne 0)
	{
		throw "Client RDP transport probe failed with exit code $LASTEXITCODE."
	}
	if (-not $serverProcess.WaitForExit(30000))
	{
		throw "Server RDP transport probe did not exit within 30 seconds."
	}
	$serverExitCode = $serverProcess.ExitCode
	if ($serverExitCode -ne 0)
	{
		throw "Server RDP transport probe failed with exit code $serverExitCode."
	}

	Write-Host "RDP Relay transport integration passed for windows-$Architecture $Configuration."
}
finally
{
	if ($serverProcess -ne $null -and -not $serverProcess.HasExited)
	{
		Stop-Process -Id $serverProcess.Id -Force
	}
	if ($relayProcess -ne $null -and -not $relayProcess.HasExited)
	{
		Stop-Process -Id $relayProcess.Id -Force
	}
	Restore-RDSEnvironmentVariable -Name "RELAY_TLS_CERT" -Value $previousRelayCertificate
	Restore-RDSEnvironmentVariable -Name "RELAY_TLS_KEY" -Value $previousRelayPrivateKey
	Restore-RDSEnvironmentVariable -Name "RDS_RELAY_CERT_SHA256" -Value $previousRelayFingerprint
}
