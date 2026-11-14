param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39230,
	[ValidateRange(0, 1024)]
	[int]$PayloadMiB = 0,
	[switch]$KeepPayload
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "relay-tls-test-helpers.ps1")

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$relayExecutable = Join-Path $relayDirectory "relay.exe"
$probeExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\task_channel_probe.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\task-channel-$Architecture-$Configuration"
if ($PayloadMiB -gt 0)
{
	$resultDirectory += "-$PayloadMiB-MiB"
}
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$testKey = "30415263748596a7b8c9daebfc0d1e2f30415263748596a7b8c9daebfc0d1e2f"

if (-not (Test-Path -LiteralPath $probeExecutable))
{
	throw "Task channel probe was not built: $probeExecutable"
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
		throw "Go Relay exited before the task integration test started."
	}
	$probeArguments = @("127.0.0.1", $Port, $testKey, $resultDirectory)
	if ($PayloadMiB -gt 0)
	{
		$probeArguments += $PayloadMiB
	}
	& $probeExecutable @probeArguments | Tee-Object -FilePath (Join-Path $resultDirectory "probe-output.log")
	if ($LASTEXITCODE -ne 0)
	{
		throw "Task channel probe failed with exit code $LASTEXITCODE."
	}
	Write-Host "Task channel integration passed for windows-$Architecture $Configuration."
	if ($PayloadMiB -gt 0 -and -not $KeepPayload)
	{
		foreach ($fileName in @("client-source.bin", "server-source.bin", "received-client-source.bin", "received-server-source.bin"))
		{
			Remove-Item -LiteralPath (Join-Path $resultDirectory $fileName)
		}
	}
}
finally
{
	if ($relayProcess -ne $null -and -not $relayProcess.HasExited)
	{
		Stop-Process -Id $relayProcess.Id -Force
	}
	Restore-RDSEnvironmentVariable -Name "RELAY_TLS_CERT" -Value $previousRelayCertificate
	Restore-RDSEnvironmentVariable -Name "RELAY_TLS_KEY" -Value $previousRelayPrivateKey
	Restore-RDSEnvironmentVariable -Name "RDS_RELAY_CERT_SHA256" -Value $previousRelayFingerprint
}
