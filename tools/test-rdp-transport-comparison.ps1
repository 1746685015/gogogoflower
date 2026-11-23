param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Release",
	[ValidateSet("direct", "loopback")]
	[string]$Backend = "direct",
	[ValidateRange(1, 30)]
	[int]$Rounds = 3,
	[ValidateRange(1024, 65535)]
	[int]$Port = 39300,
	[ValidateRange(1024, 65535)]
	[int]$DataPort = 39301
)

$ErrorActionPreference = "Stop"
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$runId = [Guid]::NewGuid().ToString("N")
$resultDirectory = Join-Path $repositoryRoot "out\test-results\rdp-comparison-$Architecture-$Configuration-$runId"
New-Item -ItemType Directory -Path $resultDirectory | Out-Null
$samplesPath = Join-Path $resultDirectory "samples.csv"
$integrationScript = Join-Path $PSScriptRoot "test-rdp-transport-integration.ps1"
$startupPattern = '^RDP_STARTUP transport=(tcp|kcp) start_to_pair_ms=(\d+) pair_to_streaming_ms=(\d+) start_to_streaming_ms=(\d+)$'
$failureCount = 0

# Each pair uses the same kturn binary configuration and reverses run order on alternate rounds.
for ($round = 1; $round -le $Rounds; ++$round)
{
	$modes = if ($round % 2 -eq 1) { @("tcp", "kcp") } else { @("kcp", "tcp") }
	foreach ($mode in $modes)
	{
		$sampleDirectory = Join-Path $resultDirectory "$round-$mode"
		$passed = $false
		try
		{
			& $integrationScript -Architecture $Architecture -Configuration $Configuration -Backend $Backend `
				-Kcp -TransportMode $mode -Port $Port -DataPort $DataPort -LiveHoldSeconds 5 `
				-ResultDirectory $sampleDirectory
			$passed = $true
		}
		catch
		{
			Write-Warning "Round $round $mode failed. $($_.Exception.Message)"
		}
		foreach ($role in @("server", "client"))
		{
			$logPath = Join-Path $sampleDirectory "$role-error.log"
			$timings = @(if (Test-Path -LiteralPath $logPath) { Select-String -LiteralPath $logPath -Pattern $startupPattern })
			$timing = if ($timings.Count -eq 1) { $timings[0].Matches[0] }
			$samplePassed = $passed -and $null -ne $timing -and $timing.Groups[1].Value -eq $mode
			if (-not $samplePassed) { ++$failureCount }
			[PSCustomObject]@{
				round = $round
				transport = $mode
				role = $role
				result = if ($samplePassed) { "PASS" } else { "FAIL" }
				start_to_pair_ms = if ($samplePassed) { [long]$timing.Groups[2].Value }
				pair_to_streaming_ms = if ($samplePassed) { [long]$timing.Groups[3].Value }
				start_to_streaming_ms = if ($samplePassed) { [long]$timing.Groups[4].Value }
			} | Export-Csv -LiteralPath $samplesPath -NoTypeInformation -Append -Encoding UTF8
		}
	}
}

Write-Host "Local RDP startup comparison saved to $samplesPath"
if ($failureCount -gt 0) { throw "$failureCount endpoint samples failed. See $resultDirectory" }
