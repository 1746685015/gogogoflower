param(
	[ValidatePattern('^[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?$')]
	[string]$Version = "0.1.0",
	[ValidatePattern('^[A-Za-z0-9.:-]*$')]
	[string]$RelayAddress = "",
	[ValidateRange(1, 65535)]
	[int]$RelayPort = 50031,
	[ValidatePattern('^(?:[0-9A-Fa-f]{64})?$')]
	[string]$RelayCertificateSha256 = ""
)

$ErrorActionPreference = "Stop"
$repositoryRoot = Split-Path -Parent $PSScriptRoot
$commit = (& git -C $repositoryRoot rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) { throw "Source commit could not be resolved." }
$suffix = [DateTime]::UtcNow.ToString("yyyyMMdd-HHmmss") + "-" + [Guid]::NewGuid().ToString("N").Substring(0, 8)
$releaseRoot = Join-Path $repositoryRoot ("out\releases\remote-desktop-$Version-" + $commit.Substring(0, 8) + "-$suffix")
New-Item -ItemType Directory -Path $releaseRoot | Out-Null
$go = Get-Command go -ErrorAction Stop
$cmake = Get-Command cmake -ErrorAction Stop
$previousGoOS = $env:GOOS
$previousGoArch = $env:GOARCH
$previousCgo = $env:CGO_ENABLED
try
{
	foreach ($architecture in @("x64", "x86"))
	{
		$binaryDirectory = Join-Path $repositoryRoot "out\release-build\windows-$architecture-static"
		New-Item -ItemType Directory -Path $binaryDirectory -Force | Out-Null
		$platform = if ($architecture -eq "x64") { "x64" } else { "Win32" }
		$configureLog = Join-Path $binaryDirectory "release-configure.log"
		& $cmake.Source -S $repositoryRoot -B $binaryDirectory -G "Visual Studio 17 2022" -A $platform `
			-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
			"-DRDS_DEFAULT_RELAY_ADDRESS=$RelayAddress" "-DRDS_DEFAULT_RELAY_PORT=$RelayPort" `
			"-DRDS_DEFAULT_RELAY_PIN=$RelayCertificateSha256" *> $configureLog
		if ($LASTEXITCODE -ne 0) { throw "Release configure failed. See $configureLog" }
		$buildLog = Join-Path $binaryDirectory "release-build.log"
		& $cmake.Source --build $binaryDirectory --config Release --parallel 6 `
			--target remote_desktop remote_client remote_server vs_remote_debug_target *> $buildLog
		if ($LASTEXITCODE -ne 0) { throw "Release build failed. See $buildLog" }
		$destination = Join-Path $releaseRoot "windows-$architecture"
		New-Item -ItemType Directory -Path $destination | Out-Null
		Copy-Item -LiteralPath (Join-Path $binaryDirectory "desktop-win32\Release\remote_desktop.exe") -Destination $destination
		Copy-Item -LiteralPath (Join-Path $binaryDirectory "client-win32\Release\remote_client.exe") -Destination $destination
		Copy-Item -LiteralPath (Join-Path $binaryDirectory "server-win32\Release\remote_server.exe") -Destination $destination
		Copy-Item -LiteralPath (Join-Path $binaryDirectory "Release\vs_remote_debug_target.exe") -Destination $destination
		Copy-Item -LiteralPath (Join-Path $binaryDirectory "Release\vs_remote_debug_target.pdb") -Destination $destination
		& (Join-Path $destination "vs_remote_debug_target.exe") --self-test
		if ($LASTEXITCODE -ne 0) { throw "Packaged debug target self-test failed." }
		$env:GOOS = "windows"
		$env:GOARCH = if ($architecture -eq "x64") { "amd64" } else { "386" }
		$env:CGO_ENABLED = "0"
		Push-Location (Join-Path $repositoryRoot "relay-go")
		try
		{
			& $go.Source build -trimpath -o (Join-Path $destination "kturn.exe") ./cmd/kturn
			if ($LASTEXITCODE -ne 0) { throw "Windows kturn build failed." }
		}
		finally { Pop-Location }
		Write-Host "Packaged windows-$architecture."
	}
	$linuxDirectory = Join-Path $releaseRoot "linux-amd64"
	New-Item -ItemType Directory -Path $linuxDirectory | Out-Null
	$env:GOOS = "linux"
	$env:GOARCH = "amd64"
	Push-Location (Join-Path $repositoryRoot "relay-go")
	try
	{
		& $go.Source build -trimpath -o (Join-Path $linuxDirectory "kturn") ./cmd/kturn
		if ($LASTEXITCODE -ne 0) { throw "Linux kturn cross-build failed." }
	}
	finally { Pop-Location }
	foreach ($asset in @("kturn.service", "kturn.env.example"))
	{
		Copy-Item -LiteralPath (Join-Path $repositoryRoot "deploy\linux\$asset") -Destination $linuxDirectory
	}
	New-Item -ItemType Directory -Path (Join-Path $releaseRoot "docs") | Out-Null
	New-Item -ItemType Directory -Path (Join-Path $releaseRoot "tools") | Out-Null
	New-Item -ItemType Directory -Path (Join-Path $releaseRoot "tests\manual") | Out-Null
	foreach ($relative in @("LICENSE", "docs\deployment.md", "docs\known-limitations.md",
		"docs\vs-remote-debugging.md", "tools\check-vs-remote-debug.ps1", "tests\manual\vs_remote_debug_target.cpp"))
	{
		Copy-Item -LiteralPath (Join-Path $repositoryRoot $relative) -Destination (Join-Path $releaseRoot $relative)
	}
	@'
# 远程协助系统

按本机架构选择 windows-x64 或 windows-x86。
两台电脑运行 remote_desktop.exe。被控电脑开启接收，控制电脑输入对方识别码和验证码。
发布时可指定默认中继。未预配置的版本在中继设置中填写同一个 kturn 域名和控制端口。

Linux amd64 中继运行前执行 chmod +x kturn。下面命令中的域名和证书路径需要换成实际值。

```sh
./kturn -control-address 0.0.0.0:50031 -data-address 0.0.0.0:50033 -data-public-address relay.example.com:50033 -tls-cert /path/fullchain.pem -tls-key /path/privkey.pem
```

控制 TCP 和数据 UDP 端口分别为 50031、50033。端点验证域名与系统证书信任。
在支持当前 Go 版本的 Windows 上，中继使用同目录 kturn.exe 和相同参数。Win7 验收时将中继放在 Win10、Win11 或 Linux。
RDS_RDP_BACKEND 可设置 auto、direct 或 loopback，RDS_TRANSPORT_MODE 可设置 auto、kcp 或 tcp。

Visual Studio 远程调试样例和匹配的 PDB 位于对应架构目录。使用步骤见 [VS 调试验收](docs/vs-remote-debugging.md)。

源码版本、构建工具与签名状态记录在 build-info.json，各文件摘要记录在 SHA256SUMS。
本包使用静态 MSVC CRT。公网 Windows 10/11 双机联调见 [部署说明](docs/deployment.md)，兼容性见 [已知限制](docs/known-limitations.md)。
Linux 常驻服务配置位于 linux-amd64/kturn.service 和 kturn.env.example。
'@ | Set-Content -LiteralPath (Join-Path $releaseRoot "README.md") -Encoding UTF8
	$licenseDirectory = Join-Path $releaseRoot "licenses"
	New-Item -ItemType Directory -Path $licenseDirectory | Out-Null
	Copy-Item -LiteralPath (Join-Path $repositoryRoot "third_party\kcp\LICENSE") -Destination (Join-Path $licenseDirectory "kcp-LICENSE")
	Copy-Item -LiteralPath (Join-Path $repositoryRoot "third_party\kcp\README.gogogoflower.md") -Destination $licenseDirectory
	$goRoot = (& $go.Source env GOROOT).Trim()
	Copy-Item -LiteralPath (Join-Path $goRoot "LICENSE") -Destination (Join-Path $licenseDirectory "go-LICENSE")
	$dirty = @(& git -C $repositoryRoot status --porcelain).Count -ne 0
	$manifest = [ordered]@{
		version = $Version
		sourceCommit = $commit
		sourceDirty = $dirty
		createdUtc = [DateTime]::UtcNow.ToString("o")
		goVersion = (& $go.Source version).Trim()
		cmakeVersion = (& $cmake.Source --version | Select-Object -First 1)
		msvcRuntime = "MultiThreaded static CRT"
		linuxBinary = "Cross-compiled; runtime verification requires Linux"
		codeSigning = "Unsigned"
	}
	$manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $releaseRoot "build-info.json") -Encoding UTF8
	$files = Get-ChildItem -LiteralPath $releaseRoot -File -Recurse | Sort-Object FullName
	$hashes = foreach ($file in $files)
	{
		$relative = $file.FullName.Substring($releaseRoot.Length + 1).Replace('\', '/')
		(Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant() + "  " + $relative
	}
	[IO.File]::WriteAllText((Join-Path $releaseRoot "SHA256SUMS"), ($hashes -join "`n") + "`n", [Text.UTF8Encoding]::new($false))
	$archive = $releaseRoot + ".zip"
	Compress-Archive -LiteralPath $releaseRoot -DestinationPath $archive
	Write-Host "Release archive $archive"
	Write-Host ("SHA256 " + (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash.ToLowerInvariant())
}
finally
{
	$env:GOOS = $previousGoOS
	$env:GOARCH = $previousGoArch
	$env:CGO_ENABLED = $previousCgo
}
