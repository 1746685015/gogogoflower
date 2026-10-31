param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39230
)

$ErrorActionPreference = "Stop"

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$relayExecutable = Join-Path $relayDirectory "relay.exe"
$probeExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\task_channel_probe.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\task-channel-$Architecture-$Configuration"
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$testKey = "m5-task-channel-test"

if (-not (Test-Path -LiteralPath $probeExecutable))
{
	throw "Task channel probe was not built: $probeExecutable"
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
try
{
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
	& $probeExecutable 127.0.0.1 $Port $testKey $resultDirectory
	if ($LASTEXITCODE -ne 0)
	{
		throw "Task channel probe failed with exit code $LASTEXITCODE."
	}
	Write-Host "Task channel integration passed for windows-$Architecture $Configuration."
}
finally
{
	if ($relayProcess -ne $null -and -not $relayProcess.HasExited)
	{
		Stop-Process -Id $relayProcess.Id -Force
	}
}
