<#
.SYNOPSIS
    Run comprehensive two-machine ECS/Relay E2E functional + UX/video-sync benchmark suite
    against a remote PC running remote_desktop.exe.
.EXAMPLE
    .\tools\run-remote-e2e.ps1 -Code "984269698" -Mode deep -SampleSeconds 12
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$Code,

    [ValidateSet('deep', 'full', 'desktop', 'terminal')]
    [string]$Mode = 'deep',

    [ValidateSet('x64', 'x86')]
    [string]$Arch = 'x64',

    [string]$Relay = '8.162.7.244',
    [int]$Port = 50031,
    [string]$Pin = 'E2416C1AA40821A9C192472B7BDF854F14D44AA43E77C2072786BDE5E4387F77',
    [int]$FileSizeKb = 256,
    [int]$ConcurrentFileKb = 512,
    [int]$SampleSeconds = 12,
    [int]$ApprovalTimeout = 90,
    [switch]$SkipApprovalTests,
    [switch]$NoPreview,
    [string]$ReportPath = ''
)

$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$probe = Join-Path $repoRoot "out\build\windows-$Arch\Release\remote_e2e_probe.exe"
if (-not (Test-Path $probe)) {
    throw "未找到探针程序：$probe，请先编译 windows-$Arch Release。"
}

if ([string]::IsNullOrWhiteSpace($ReportPath)) {
    $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
    $ReportPath = Join-Path $repoRoot "out\test-results\remote-e2e-$Arch-$Mode-$stamp.md"
}

$argsList = @(
    '--code', $Code,
    '--mode', $Mode,
    '--relay', $Relay,
    '--port', "$Port",
    '--pin', $Pin,
    '--file-size-kb', "$FileSizeKb",
    '--concurrent-file-kb', "$ConcurrentFileKb",
    '--sample-seconds', "$SampleSeconds",
    '--approval-timeout', "$ApprovalTimeout",
    '--report', $ReportPath
)
if ($SkipApprovalTests) {
    $argsList += '--skip-approval-tests'
}
if ($NoPreview) {
    $argsList += '--no-preview'
}

& $probe @argsList
exit $LASTEXITCODE
