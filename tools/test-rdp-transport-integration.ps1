param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39200,
	[switch]$Kcp,
	[switch]$WildcardDataListener,
	[switch]$WithholdClientReady,
	[switch]$WithholdViewerReady,
	[switch]$FallbackAfterKcpFailure,
	[switch]$FallbackAfterAckTimeout,
	[switch]$RebindDataPort,
	[switch]$RotateKeys,
	[ValidateRange(1024, 65535)]
	[int]$ProxyPort = 39202,
	[ValidateRange(0, 120)]
	[int]$LeaseHoldSeconds = 0,
	[ValidateRange(0, 28800)]
	[int]$LiveHoldSeconds = 0,
	[ValidateRange(0, 1024)]
	[int]$FilePayloadMiB = 0,
	[ValidateRange(0, 12)]
	[int]$VisualSamples = 0,
	[switch]$VisualDocument,
	[switch]$VisualBurst,
	[ValidateRange(0, 500)]
	[int]$VisualLinkDelayMs = 0,
	[ValidateRange(0, 100)]
	[int]$VisualLinkMbps = 0,
	[ValidateSet("auto", "kcp", "tcp")]
	[string]$TransportMode = "auto",
	[ValidateSet("direct", "loopback")]
	[string]$Backend = "direct",
	[ValidateRange(1024, 65535)]
	[int]$DataPort = 39201,
	[string]$ResultDirectory = "",
	[string]$ProbePath = ""
)

$ErrorActionPreference = "Stop"
$visualLink = $VisualLinkMbps -gt 0
if (($VisualLinkDelayMs -gt 0 -and -not $visualLink) -or ($visualLink -and
	($VisualSamples -eq 0 -or -not $Kcp -or $TransportMode -ne "kcp" -or $WildcardDataListener -or
	$ProxyPort -in @($DataPort, $Port))))
{
	throw "The visual link requires a positive rate, visual samples, explicit KCP, and a distinct loopback proxy port."
}
if (($VisualDocument -or $VisualBurst) -and $VisualSamples -eq 0)
{
	throw "Document sampling requires at least one visual sample."
}
if ($VisualSamples -gt 0 -and ($LiveHoldSeconds -gt 0 -or $FilePayloadMiB -gt 0 -or $LeaseHoldSeconds -gt 0 -or
	$WithholdClientReady -or $WithholdViewerReady -or $FallbackAfterKcpFailure -or $FallbackAfterAckTimeout -or
	$RebindDataPort -or $RotateKeys -or $TransportMode -eq "auto" -or ($TransportMode -eq "kcp" -and -not $Kcp)))
{
	throw "Visual sampling requires an explicit transport and runs without separate holds or fault injection."
}
if ($FilePayloadMiB -gt 0 -and ($LiveHoldSeconds -lt 1 -or $FallbackAfterKcpFailure -or $FallbackAfterAckTimeout -or
	$WithholdClientReady -or $WithholdViewerReady))
{
	throw "Concurrent file verification requires an active streaming hold."
}
if ($RotateKeys -and (-not $Kcp -or ($LeaseHoldSeconds -lt 20 -and $LiveHoldSeconds -lt 20)))
{
	throw "Traffic key rotation requires KCP and a lease hold of at least 20 seconds."
}
if ($RebindDataPort -and (-not $Kcp -or ($LeaseHoldSeconds -lt 14 -and $LiveHoldSeconds -lt 14) -or $FallbackAfterAckTimeout -or
	$ProxyPort -eq $DataPort))
{
	throw "NAT rebinding requires KCP, a distinct proxy port and a lease hold of at least 14 seconds."
}
if ($WildcardDataListener -and -not $Kcp)
{
	throw "WildcardDataListener requires KCP."
}
if ($LeaseHoldSeconds -gt 0 -and (-not $Kcp -or $TransportMode -eq "tcp" -or $LeaseHoldSeconds -lt 14 -or
	$WithholdClientReady -or $WithholdViewerReady -or $FallbackAfterKcpFailure -or $FallbackAfterAckTimeout))
{
	throw "Lease lifetime verification requires KCP, at least 14 seconds and no injected readiness fault."
}
if ($WithholdClientReady -and -not $Kcp)
{
	throw "WithholdClientReady requires the KCP transport."
}
if ($WithholdClientReady -and $WithholdViewerReady)
{
	throw "Only one readiness fault can be injected per run."
}
if ($FallbackAfterKcpFailure -and (-not $Kcp -or $WithholdClientReady -or $WithholdViewerReady -or $TransportMode -ne "auto"))
{
	throw "FallbackAfterKcpFailure requires KCP and cannot be combined with another readiness fault."
}
if ($FallbackAfterAckTimeout -and (-not $Kcp -or $WithholdClientReady -or $WithholdViewerReady -or
	$FallbackAfterKcpFailure -or $TransportMode -ne "auto" -or $ProxyPort -eq $DataPort))
{
	throw "ACK timeout injection requires automatic KCP, a distinct proxy port and no other fault."
}
. (Join-Path $PSScriptRoot "relay-tls-test-helpers.ps1")

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$resultDirectory = if ([string]::IsNullOrEmpty($ResultDirectory))
{
	Join-Path $repositoryRoot "out\test-results\rdp-transport"
}
elseif ([IO.Path]::IsPathRooted($ResultDirectory))
{
	$ResultDirectory
}
else
{
	Join-Path $repositoryRoot $ResultDirectory
}
$relayName = if ($Kcp) { "kturn.exe" } else { "relay.exe" }
$relayExecutable = Join-Path $resultDirectory $relayName
$relayTarget = if ($Kcp) { "./cmd/kturn" } else { "./cmd/relay" }
$probeExecutable = if ($ProbePath)
{
	(Resolve-Path -LiteralPath $ProbePath).Path
}
else
{
	Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\rdp_transport_probe.exe"
}
$serverOutput = Join-Path $resultDirectory "server-output.log"
$serverError = Join-Path $resultDirectory "server-error.log"
$clientOutput = Join-Path $resultDirectory "client-output.log"
$clientError = Join-Path $resultDirectory "client-error.log"
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$proxyExecutable = Join-Path $resultDirectory "testudp.exe"
$proxyOutput = Join-Path $resultDirectory "proxy-output.log"
$proxyError = Join-Path $resultDirectory "proxy-error.log"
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
	& $goCommand.Source build -o $relayExecutable $relayTarget
	if ($LASTEXITCODE -ne 0)
	{
		throw "Go Relay build failed with exit code $LASTEXITCODE."
	}
	if ($FallbackAfterAckTimeout -or $RebindDataPort)
	{
		& $goCommand.Source build -o $proxyExecutable ./cmd/testudp
		if ($LASTEXITCODE -ne 0)
		{
			throw "UDP fault proxy build failed."
		}
	}
}
finally
{
	Pop-Location
}

$relayProcess = $null
$serverProcess = $null
$clientProcess = $null
$proxyProcess = $null
$previousRelayCertificate = $env:RELAY_TLS_CERT
$previousRelayPrivateKey = $env:RELAY_TLS_KEY
$previousRelayFingerprint = $env:RDS_RELAY_CERT_SHA256
$previousTransportMode = $env:RDS_TRANSPORT_MODE
$previousRdpBackend = $env:RDS_RDP_BACKEND
$previousTestProxy = $env:RDS_TEST_UDP_PROXY
$previousTestKeyRotation = $env:RDS_TEST_KEY_ROTATION
$previousStreamHold = $env:RDS_TEST_STREAM_HOLD
$previousStreamFileSize = $env:RDS_TEST_STREAM_FILE_MIB
$previousStreamFileDirectory = $env:RDS_TEST_STREAM_FILE_DIRECTORY
$previousVisualSamples = $env:RDS_TEST_VISUAL_SAMPLES
$previousVisualDocument = $env:RDS_TEST_VISUAL_DOCUMENT
$previousVisualBurst = $env:RDS_TEST_VISUAL_BURST
$streamFileDirectory = $null
try
{
	$env:RELAY_TLS_CERT = $tlsMaterial.CertificatePath
	$env:RELAY_TLS_KEY = $tlsMaterial.PrivateKeyPath
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint
	$env:RDS_TRANSPORT_MODE = $TransportMode
	$env:RDS_RDP_BACKEND = $Backend
	if ($RotateKeys) { $env:RDS_TEST_KEY_ROTATION = "1" }
	if ($LiveHoldSeconds -gt 0) { $env:RDS_TEST_STREAM_HOLD = $LiveHoldSeconds.ToString() }
	$env:RDS_TEST_VISUAL_SAMPLES = if ($VisualSamples -gt 0) { $VisualSamples.ToString() } else { $null }
	$env:RDS_TEST_VISUAL_DOCUMENT = if ($VisualDocument) { "1" } else { $null }
	$env:RDS_TEST_VISUAL_BURST = if ($VisualBurst) { "1" } else { $null }
	if ($LiveHoldSeconds -gt 0 -or $VisualSamples -gt 0)
	{
		$streamFileDirectory = Join-Path $resultDirectory ("stream-files-" + [Guid]::NewGuid().ToString("N"))
		New-Item -ItemType Directory -Path $streamFileDirectory | Out-Null
		$env:RDS_TEST_STREAM_FILE_DIRECTORY = $streamFileDirectory
	}
	if ($FilePayloadMiB -gt 0) { $env:RDS_TEST_STREAM_FILE_MIB = $FilePayloadMiB.ToString() }
	if ($RebindDataPort -or $visualLink)
	{
		$env:RDS_TEST_UDP_PROXY = $ProxyPort.ToString()
	}
	$relayArguments = @("-address", "127.0.0.1:$Port", "-pair-timeout", "30s")
	if ($Kcp)
	{
		$relayArguments = @("-control-address", "127.0.0.1:$Port", "-data-address", "127.0.0.1:$DataPort",
			"-data-public-address", "127.0.0.1:$DataPort",
			"-tls-cert", $tlsMaterial.CertificatePath, "-tls-key", $tlsMaterial.PrivateKeyPath)
		if ($VisualSamples -gt 0 -and -not $WildcardDataListener)
		{
			$relayArguments += "-allow-legacy-pairing=true"
		}
		if ($WildcardDataListener)
		{
			$relayArguments = @("-control-address", "127.0.0.1:$Port", "-data-address", "0.0.0.0:$DataPort",
				"-data-public-address", "127.0.0.1:$DataPort", "-tls-cert", $tlsMaterial.CertificatePath,
				"-tls-key", $tlsMaterial.PrivateKeyPath)
		}
		if ($LeaseHoldSeconds -gt 0 -or $LiveHoldSeconds -gt 0)
		{
			$relayArguments += @("-data-route-ttl", "12s")
		}
		# Start-Process joins arguments into one command line; TLS paths may contain spaces.
		$relayArguments = $relayArguments | ForEach-Object { '"' + $_ + '"' }
	}
	$relayProcess = Start-Process `
		-FilePath $relayExecutable `
		-ArgumentList $relayArguments `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $relayOutput `
		-RedirectStandardError $relayError
	Start-Sleep -Milliseconds 500
	if ($relayProcess.HasExited)
	{
		throw "Go Relay exited before the RDP transport test started."
	}
	if ($visualLink)
	{
		$pythonCommand = Get-Command python -ErrorAction Stop
		$linkScript = Join-Path $PSScriptRoot "test-rdp-visual-link.py"
		$proxyProcess = Start-Process -FilePath $pythonCommand.Source -PassThru -WindowStyle Hidden `
			-ArgumentList @('"' + $linkScript + '"', $ProxyPort, $DataPort, $VisualLinkDelayMs, $VisualLinkMbps) `
			-RedirectStandardOutput $proxyOutput -RedirectStandardError $proxyError
		Start-Sleep -Milliseconds 300
		if ($proxyProcess.HasExited)
		{
			throw "Visual link simulator exited before the test."
		}
	}
	elseif ($FallbackAfterAckTimeout -or $RebindDataPort)
	{
		$proxyArguments = @("-address", "127.0.0.1:$ProxyPort", "-target", "127.0.0.1:$DataPort")
		if ($RebindDataPort) { $proxyArguments += @("-rebind-after", "3s") }
		else { $proxyArguments += "-drop-data" }
		$proxyProcess = Start-Process -FilePath $proxyExecutable `
			-ArgumentList $proxyArguments `
			-PassThru -WindowStyle Hidden -RedirectStandardOutput $proxyOutput -RedirectStandardError $proxyError
		Start-Sleep -Milliseconds 300
		if ($proxyProcess.HasExited)
		{
			throw "UDP fault proxy exited before the test."
		}
	}

	$serverArguments = @("server", "127.0.0.1", $Port.ToString(), $testKey)
	if ($FallbackAfterKcpFailure)
	{
		$serverArguments += "--fallback-ready"
	}
	if ($FallbackAfterAckTimeout)
	{
		$serverArguments += "--fallback-ack=$ProxyPort"
	}
	if ($LeaseHoldSeconds -gt 0)
	{
		$serverArguments += "--lease-hold=$LeaseHoldSeconds"
	}
	$serverProcess = Start-Process `
		-FilePath $probeExecutable `
		-ArgumentList $serverArguments `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $serverOutput `
		-RedirectStandardError $serverError
	$serverProcessHandle = $serverProcess.Handle
	Start-Sleep -Milliseconds 500

	$clientArguments = @("client", "127.0.0.1", $Port.ToString(), $testKey)
	if ($WithholdClientReady)
	{
		$clientArguments += "--withhold-ready"
	}
	if ($WithholdViewerReady)
	{
		$clientArguments += "--withhold-viewer-ready"
	}
	if ($FallbackAfterKcpFailure)
	{
		$clientArguments += "--fallback-ready"
	}
	if ($FallbackAfterAckTimeout)
	{
		$clientArguments += "--fallback-ack=$ProxyPort"
	}
	if ($LeaseHoldSeconds -gt 0)
	{
		$clientArguments += "--lease-hold=$LeaseHoldSeconds"
	}
	$clientProcess = Start-Process `
		-FilePath $probeExecutable `
		-ArgumentList $clientArguments `
		-PassThru `
		-WindowStyle Hidden `
		-RedirectStandardOutput $clientOutput `
		-RedirectStandardError $clientError
	$clientProcessHandle = $clientProcess.Handle
	$testWatch = [System.Diagnostics.Stopwatch]::StartNew()
	$secondsPerVisualSample = if ($VisualBurst) { 45 } else { 24 }
	$testTimeoutSeconds = 65 + $LeaseHoldSeconds + $LiveHoldSeconds + $FilePayloadMiB * 2 + $VisualSamples * $secondsPerVisualSample
	$nextResourceSample = 0
	while (-not $clientProcess.WaitForExit(1000))
	{
		if ($testWatch.Elapsed.TotalSeconds -ge $testTimeoutSeconds)
		{
			throw "Client RDP transport probe did not exit within $testTimeoutSeconds seconds."
		}
		if ($streamFileDirectory -ne $null -and $testWatch.Elapsed.TotalSeconds -ge $nextResourceSample)
		{
			foreach ($sample in @(@{ Role = "server"; Process = $serverProcess },
				@{ Role = "client"; Process = $clientProcess }, @{ Role = "relay"; Process = $relayProcess }))
			{
				$sample.Process.Refresh()
				if (-not $sample.Process.HasExited)
				{
					[PSCustomObject]@{
						elapsed_ms = $testWatch.ElapsedMilliseconds
						role = $sample.Role
						cpu_time_ms = [long]$sample.Process.TotalProcessorTime.TotalMilliseconds
						working_set_bytes = $sample.Process.WorkingSet64
						private_bytes = $sample.Process.PrivateMemorySize64
						handles = $sample.Process.HandleCount
						threads = $sample.Process.Threads.Count
					} | Export-Csv -LiteralPath (Join-Path $streamFileDirectory "resource-samples.csv") `
						-NoTypeInformation -Append -Encoding UTF8
				}
			}
			$nextResourceSample = $testWatch.Elapsed.TotalSeconds + 5
		}
	}
	$clientExitCode = $clientProcess.ExitCode
	Get-Content -LiteralPath $clientOutput | Write-Host
	Get-Content -LiteralPath $clientError | Write-Host
	$expectedExitCode = if ($WithholdClientReady) { 13 } elseif ($WithholdViewerReady) { 14 } else { 0 }
	if ($clientExitCode -ne $expectedExitCode)
	{
		throw "Client RDP transport probe exit code was $clientExitCode; expected $expectedExitCode."
	}
	if (-not $serverProcess.WaitForExit(30000))
	{
		throw "Server RDP transport probe did not exit within 30 seconds."
	}
	$serverExitCode = $serverProcess.ExitCode
	if ($serverExitCode -ne $expectedExitCode)
	{
		throw "Server RDP transport probe exit code was $serverExitCode; expected $expectedExitCode."
	}
	if ($WithholdClientReady)
	{
		$combinedOutput = (Get-Content -LiteralPath $serverError -Raw) + (Get-Content -LiteralPath $clientError -Raw)
		if ($combinedOutput.Contains("RDP COM host initialized"))
		{
			throw "RDP initialized before both endpoints confirmed transport readiness."
		}
		Write-Host "Missing Client ready was rejected before RDP startup for windows-$Architecture $Configuration."
		return
	}
	if ($WithholdViewerReady)
	{
		foreach ($logPath in @($serverError, $clientError))
		{
			if (-not (Get-Content -LiteralPath $logPath -Raw).Contains("Viewer authentication/streaming barrier=0"))
			{
				throw "Missing Viewer ready did not leave both endpoints behind the streaming barrier."
			}
		}
		Write-Host "Missing Viewer ready timed out without entering Streaming for windows-$Architecture $Configuration."
		return
	}

	if ($FallbackAfterKcpFailure -or $FallbackAfterAckTimeout)
	{
		foreach ($logPath in @($serverError, $clientError))
		{
			$probeLog = Get-Content -LiteralPath $logPath -Raw
			if (-not $probeLog.Contains("Fallback replaced session") -or
				-not $probeLog.Contains("Viewer authentication/streaming barrier=1"))
			{
				throw "TLS fallback did not replace the session and authenticate the new Viewer."
			}
			if ($FallbackAfterAckTimeout -and -not $probeLog.Contains("UDP DATA blackhole detected by ACK timeout"))
			{
				throw "The injected UDP blackhole did not trigger ACK timeout."
			}
		}
	}
	if ($LeaseHoldSeconds -gt 0)
	{
		foreach ($logPath in @($serverError, $clientError))
		{
			if (-not (Get-Content -LiteralPath $logPath -Raw).Contains("KCP lease renewed beyond original route expiration"))
			{
				throw "KCP did not survive its initial route lease."
			}
		}
	}
	if ($RebindDataPort -and -not (Get-Content -LiteralPath $proxyOutput -Raw).Contains("Test UDP proxy rebound"))
	{
		throw "The NAT mapping change was not injected."
	}
	if ($RotateKeys)
	{
		foreach ($logPath in @($serverError, $clientError))
		{
			if (-not (Get-Content -LiteralPath $logPath -Raw).Contains("KCP traffic keys rotated in both directions"))
			{
				throw "Traffic key rotation was not verified at both endpoints."
			}
		}
	}
	if ($LiveHoldSeconds -gt 0)
	{
		foreach ($logPath in @($serverError, $clientError))
		{
			if (-not (Get-Content -LiteralPath $logPath -Raw).Contains("Authenticated RDP Streaming remained active"))
			{
				throw "The RDP session did not remain authenticated throughout the hold."
			}
		}
	}
	if ($FilePayloadMiB -gt 0)
	{
		foreach ($logPath in @($serverError, $clientError))
		{
			if (-not (Get-Content -LiteralPath $logPath -Raw).Contains("Concurrent bidirectional file transfer verified"))
			{
				throw "Concurrent file transfer did not complete while RDP remained Streaming."
			}
		}
		foreach ($fileName in @("client-stream.bin", "server-stream.bin", "received-client-stream.bin", "received-server-stream.bin"))
		{
			Remove-Item -LiteralPath (Join-Path $streamFileDirectory $fileName)
		}
	}
	if ($VisualSamples -gt 0)
	{
		if (-not (Get-Content -LiteralPath $clientError -Raw).Contains("RDP_STARTUP transport=$TransportMode "))
		{
			throw "Visual observations did not use the selected transport."
		}
		$observations = @(Select-String -LiteralPath $clientError -Pattern '^RDS_VISUAL sample=(\d+) source_to_viewer_us=(\d+)$')
		if ($observations.Count -ne $VisualSamples)
		{
			throw "Expected $VisualSamples visible desktop changes; saw $($observations.Count)."
		}
		$workload = if ($VisualBurst) { "scroll-and-hide" } elseif ($VisualDocument) { "document" } else { "marker" }
		if ($VisualBurst)
		{
			$burstMetrics = @(Select-String -LiteralPath $clientError -Pattern (
				'^RDS_VISUAL_BURST sample=(\d+) updates=(\d+) input_us=(\d+) rx_before_hide=(\d+)' +
				' rx_from_hide=(\d+) peak_pending_read=(\d+)$'))
			if ($burstMetrics.Count -ne $VisualSamples)
			{
				throw "Expected $VisualSamples scroll burst measurements; saw $($burstMetrics.Count)."
			}
		}
		$samples = for ($sampleIndex = 0; $sampleIndex -lt $observations.Count; ++$sampleIndex)
		{
			$match = $observations[$sampleIndex].Matches[0]
			if ([int]$match.Groups[1].Value -ne $sampleIndex + 1)
			{
				throw "Visual observations were missing or out of order."
			}
			$row = [ordered]@{
				sample = $sampleIndex + 1
				transport = $TransportMode
				backend = $Backend
				workload = $workload
				source_to_viewer_us = [long]$match.Groups[2].Value
			}
			if ($VisualBurst)
			{
				$burstMatch = $burstMetrics[$sampleIndex].Matches[0]
				if ([int]$burstMatch.Groups[1].Value -ne $row.sample)
				{
					throw "Visual burst measurements were out of order."
				}
				$row.updates = [int]$burstMatch.Groups[2].Value
				$row.input_us = [long]$burstMatch.Groups[3].Value
				$row.rx_before_hide = [long]$burstMatch.Groups[4].Value
				$row.rx_from_hide = [long]$burstMatch.Groups[5].Value
				$row.observed_peak_pending_read = [long]$burstMatch.Groups[6].Value
			}
			[pscustomobject]$row
		}
		$visualCsv = Join-Path $resultDirectory "visual-latency.csv"
		$samples | Export-Csv -LiteralPath $visualCsv -NoTypeInformation -Encoding UTF8
		$sortedDelays = @($samples.source_to_viewer_us | Sort-Object)
		$p50 = $sortedDelays[[int][Math]::Ceiling($sortedDelays.Count * 0.5) - 1]
		$p95 = $sortedDelays[[int][Math]::Ceiling($sortedDelays.Count * 0.95) - 1]
		Write-Host "Visible RDP updates ($VisualSamples samples): p50 $p50 us, p95 $p95 us. $visualCsv"
	}
	$transport = if ($FallbackAfterKcpFailure -or $FallbackAfterAckTimeout) { "KCP failure -> TLS/TCP restart" } elseif ($Kcp -and $TransportMode -ne "tcp") { "KCP/AEAD with readiness barrier" } else { "TLS/TCP" }
	Write-Host "RDP $transport integration passed for windows-$Architecture $Configuration."
}
finally
{
	$env:RDS_TEST_UDP_PROXY = $previousTestProxy
	$env:RDS_TEST_KEY_ROTATION = $previousTestKeyRotation
	$env:RDS_TEST_STREAM_HOLD = $previousStreamHold
	$env:RDS_TEST_STREAM_FILE_MIB = $previousStreamFileSize
	$env:RDS_TEST_STREAM_FILE_DIRECTORY = $previousStreamFileDirectory
	$env:RDS_TEST_VISUAL_SAMPLES = $previousVisualSamples
	$env:RDS_TEST_VISUAL_DOCUMENT = $previousVisualDocument
	$env:RDS_TEST_VISUAL_BURST = $previousVisualBurst
	if ($proxyProcess -ne $null -and -not $proxyProcess.HasExited)
	{
		Stop-Process -Id $proxyProcess.Id -Force
	}
	if ($clientProcess -ne $null -and -not $clientProcess.HasExited)
	{
		Stop-Process -Id $clientProcess.Id -Force
	}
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
	Restore-RDSEnvironmentVariable -Name "RDS_TRANSPORT_MODE" -Value $previousTransportMode
	Restore-RDSEnvironmentVariable -Name "RDS_RDP_BACKEND" -Value $previousRdpBackend
}
