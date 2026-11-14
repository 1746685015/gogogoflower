param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Release"
)

$ErrorActionPreference = "Stop"
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$probe = Join-Path $repositoryRoot "out\build\windows-$Architecture\$Configuration\kcp_udp_session_tests.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\kcp-weak-network"
if (-not (Test-Path -LiteralPath $probe))
{
	throw "Build kcp_udp_session_tests for $Architecture $Configuration first."
}
New-Item -ItemType Directory -Path $resultDirectory -Force | Out-Null
$csvPath = Join-Path $resultDirectory "$Architecture-$Configuration.csv"
$errorPath = Join-Path $resultDirectory "$Architecture-$Configuration-error.log"
& $probe --weak-network 2> $errorPath | Set-Content -Encoding UTF8 -LiteralPath $csvPath
if ($LASTEXITCODE -ne 0)
{
	Get-Content -LiteralPath $errorPath | Write-Host
	throw "KCP weak-network matrix failed. Partial measurements are retained at $csvPath"
}
$samples = @(Import-Csv -LiteralPath $csvPath)
if ($samples.Count -ne 24 -or @($samples | Where-Object { $_.result -ne "PASS" }).Count -ne 0)
{
	throw "KCP matrix did not produce 24 verified samples."
}
Write-Host "Verified 24 encrypted UDP/KCP samples. Measurements saved to $csvPath"
