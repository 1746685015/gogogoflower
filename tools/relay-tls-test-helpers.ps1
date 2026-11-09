function New-RDSRelayTestTlsMaterial
{
	param(
		[string]$GoExecutable,
		[string]$RelayDirectory,
		[string]$OutputDirectory,
		[ValidateSet("valid", "expired")]
		[string]$Profile = "valid"
	)

	New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
	Push-Location $RelayDirectory
	try
	{
		& $GoExecutable run ./cmd/testcert -output-directory $OutputDirectory -profile $Profile
		if ($LASTEXITCODE -ne 0)
		{
			throw "Relay test certificate generation failed with exit code $LASTEXITCODE."
		}
	}
	finally
	{
		Pop-Location
	}

	$certificatePath = Join-Path $OutputDirectory "relay-test-cert.pem"
	$privateKeyPath = Join-Path $OutputDirectory "relay-test-key.pem"
	$fingerprintPath = Join-Path $OutputDirectory "relay-test-cert.sha256"
	if ((-not (Test-Path -LiteralPath $certificatePath)) -or
		(-not (Test-Path -LiteralPath $privateKeyPath)) -or
		(-not (Test-Path -LiteralPath $fingerprintPath)))
	{
		throw "Relay test TLS material was not generated completely."
	}

	return [PSCustomObject]@{
		CertificatePath = $certificatePath
		PrivateKeyPath = $privateKeyPath
		Fingerprint = (Get-Content -LiteralPath $fingerprintPath -Raw).Trim()
	}
}

function Restore-RDSEnvironmentVariable
{
	param(
		[string]$Name,
		[AllowNull()][string]$Value
	)

	if ($null -eq $Value)
	{
		Remove-Item "Env:$Name" -ErrorAction SilentlyContinue
	}
	else
	{
		Set-Item "Env:$Name" $Value
	}
}
