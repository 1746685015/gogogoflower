param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39190
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "relay-tls-test-helpers.ps1")

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$relayExecutable = Join-Path $relayDirectory "relay.exe"
$probeExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\relay_connection_probe.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\relay-integration"
$serverOutput = Join-Path $resultDirectory "server-output.log"
$serverError = Join-Path $resultDirectory "server-error.log"
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$expiredRelayOutput = Join-Path $resultDirectory "relay-expired-output.log"
$expiredRelayError = Join-Path $resultDirectory "relay-expired-error.log"
$testKey = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"

if (-not (Test-Path -LiteralPath $probeExecutable))
{
	throw "Relay connection probe was not built: $probeExecutable"
}

& $probeExecutable client 127.0.0.1 $Port short
$invalidKeyExitCode = $LASTEXITCODE
if ($invalidKeyExitCode -ne 4)
{
	throw "Invalid pairing key was not rejected; exit code was $invalidKeyExitCode."
}

$goCommand = Get-Command go -ErrorAction Stop
New-Item -ItemType Directory -Path $resultDirectory -Force | Out-Null
$tlsMaterial = New-RDSRelayTestTlsMaterial `
	-GoExecutable $goCommand.Source `
	-RelayDirectory $relayDirectory `
	-OutputDirectory (Join-Path $resultDirectory "tls")
$expiredTlsMaterial = New-RDSRelayTestTlsMaterial `
	-GoExecutable $goCommand.Source `
	-RelayDirectory $relayDirectory `
	-OutputDirectory (Join-Path $resultDirectory "tls-expired") `
	-Profile "expired"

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
$expiredRelayProcess = $null
$serverProcess = $null
$previousRelayCertificate = $env:RELAY_TLS_CERT
$previousRelayPrivateKey = $env:RELAY_TLS_KEY
$previousRelayFingerprint = $env:RDS_RELAY_CERT_SHA256
$previousPlaintextOption = $env:RELAY_ALLOW_INSECURE_PLAINTEXT
try
{
	Remove-Item Env:RELAY_TLS_CERT -ErrorAction SilentlyContinue
	Remove-Item Env:RELAY_TLS_KEY -ErrorAction SilentlyContinue
	Remove-Item Env:RELAY_ALLOW_INSECURE_PLAINTEXT -ErrorAction SilentlyContinue
	& $relayExecutable -address "127.0.0.1:$Port" 2>$null
	if ($LASTEXITCODE -eq 0)
	{
		throw "Go Relay accepted a public control listener without TLS material."
	}

	$env:RELAY_TLS_CERT = $expiredTlsMaterial.CertificatePath
	$env:RELAY_TLS_KEY = $expiredTlsMaterial.PrivateKeyPath
	$env:RDS_RELAY_CERT_SHA256 = $expiredTlsMaterial.Fingerprint
	$expiredRelayProcess = Start-Process `
		-FilePath $relayExecutable `
		-ArgumentList "-address", "127.0.0.1:$Port", "-pair-timeout", "15s" `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $expiredRelayOutput `
		-RedirectStandardError $expiredRelayError
	Start-Sleep -Milliseconds 500
	if ($expiredRelayProcess.HasExited)
	{
		throw "Go Relay with an expired certificate exited before the negative test."
	}
	& $probeExecutable client 127.0.0.1 $Port $testKey
	if ($LASTEXITCODE -ne 5)
	{
		throw "Relay client did not reject an expired TLS certificate; exit code was $LASTEXITCODE."
	}
	Stop-Process -Id $expiredRelayProcess.Id -Force
	if (-not $expiredRelayProcess.WaitForExit(5000))
	{
		throw "Expired-certificate Relay did not stop within 5 seconds."
	}
	$expiredRelayProcess = $null

	$env:RELAY_TLS_CERT = $tlsMaterial.CertificatePath
	$env:RELAY_TLS_KEY = $tlsMaterial.PrivateKeyPath
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint
	$relayProcess = Start-Process `
		-FilePath $relayExecutable `
		-ArgumentList "-address", "127.0.0.1:$Port", "-pair-timeout", "15s" `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $relayOutput `
		-RedirectStandardError $relayError
	Start-Sleep -Milliseconds 500
	if ($relayProcess.HasExited)
	{
		throw "Go Relay exited before the integration test started."
	}

	$env:RDS_RELAY_CERT_SHA256 = "0000000000000000000000000000000000000000000000000000000000000000"
	& $probeExecutable client 127.0.0.1 $Port $testKey
	if ($LASTEXITCODE -ne 5)
	{
		throw "Relay client did not reject an incorrect TLS certificate pin; exit code was $LASTEXITCODE."
	}
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint
	Remove-Item Env:RDS_RELAY_CERT_SHA256 -ErrorAction SilentlyContinue
	& $probeExecutable client 127.0.0.1 $Port $testKey
	if ($LASTEXITCODE -ne 5)
	{
		throw "Relay client trusted an unknown certificate authority; exit code was $LASTEXITCODE."
	}
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint

	$serverProcess = Start-Process `
		-FilePath $probeExecutable `
		-ArgumentList "server", "127.0.0.1", $Port, $testKey `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $serverOutput `
		-RedirectStandardError $serverError
	$serverProcessHandle = $serverProcess.Handle
	Start-Sleep -Milliseconds 250

	& $probeExecutable client 127.0.0.1 $Port $testKey
	if ($LASTEXITCODE -ne 0)
	{
		throw "Client Relay probe failed with exit code $LASTEXITCODE."
	}

	if (-not $serverProcess.WaitForExit(15000))
	{
		throw "Server Relay probe did not exit within 15 seconds."
	}
	$serverExitCode = $serverProcess.ExitCode
	if ($serverExitCode -ne 0)
	{
		throw "Server Relay probe failed with exit code $serverExitCode."
	}

	Write-Host "Relay integration test passed for windows-$Architecture $Configuration."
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
	if ($expiredRelayProcess -ne $null -and -not $expiredRelayProcess.HasExited)
	{
		Stop-Process -Id $expiredRelayProcess.Id -Force
	}
	Restore-RDSEnvironmentVariable -Name "RELAY_TLS_CERT" -Value $previousRelayCertificate
	Restore-RDSEnvironmentVariable -Name "RELAY_TLS_KEY" -Value $previousRelayPrivateKey
	Restore-RDSEnvironmentVariable -Name "RDS_RELAY_CERT_SHA256" -Value $previousRelayFingerprint
	Restore-RDSEnvironmentVariable -Name "RELAY_ALLOW_INSECURE_PLAINTEXT" -Value $previousPlaintextOption
}
