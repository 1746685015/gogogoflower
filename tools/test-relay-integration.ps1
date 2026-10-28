param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39190
)

$ErrorActionPreference = "Stop"

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$relayExecutable = Join-Path $relayDirectory "relay.exe"
$probeExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\relay_connection_probe.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\relay-integration"
$serverOutput = Join-Path $resultDirectory "server-output.log"
$serverError = Join-Path $resultDirectory "server-error.log"
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$testKey = "m2-integration-test"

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
try
{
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
}
