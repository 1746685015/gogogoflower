param(
	[string]$Repository = "1746685015/gogogoflower",
	[string]$Branch = "main",
	[string]$Remote = "origin"
)

$ErrorActionPreference = "Stop"

function Invoke-GitText
{
	param([Parameter(ValueFromRemainingArguments = $true)][string[]]$Arguments)

	$result = & git @Arguments
	if ($LASTEXITCODE -ne 0)
	{
		throw "Git command failed: git $($Arguments -join ' ')"
	}
	return $result
}

$apiBase = "https://api.github.com/repos/$Repository"
$localCommit = (Invoke-GitText rev-parse HEAD).Trim()
$remoteReference = "refs/remotes/$Remote/$Branch"
$remoteParent = (Invoke-GitText rev-parse $remoteReference).Trim()
$credentialInput = "protocol=https`nhost=github.com`n`n"
$credentialLines = $credentialInput | git credential fill
$credential = @{}
foreach ($line in $credentialLines)
{
	if ($line -match "^([^=]+)=(.*)$")
	{
		$credential[$matches[1]] = $matches[2]
	}
}
if (-not $credential.ContainsKey("password"))
{
	throw "GitHub credential is unavailable."
}

$headers = @{
	Authorization = "Bearer $($credential['password'])"
	Accept = "application/vnd.github+json"
	"X-GitHub-Api-Version" = "2022-11-28"
	"User-Agent" = "RemoteDesktopCourseProject"
}
$parentCommit = Invoke-RestMethod `
	-Uri "$apiBase/git/commits/$remoteParent" `
	-Headers $headers

$treeEntries = @()
$changes = Invoke-GitText diff --name-status $remoteParent $localCommit
foreach ($change in $changes)
{
	$parts = $change -split "`t", 2
	$status = $parts[0]
	$path = $parts[1]
	if ($status -like "D*")
	{
		$treeEntries += @{
			path = $path
			mode = "100644"
			type = "blob"
			sha = $null
		}
		continue
	}

	$treeLine = Invoke-GitText ls-tree $localCommit -- $path
	if (-not $treeLine)
	{
		throw "Cannot resolve tree entry for $path."
	}
	$mode = ($treeLine -split "\s+")[0]
	$filePath = Join-Path (Get-Location) $path
	$fileBytes = [IO.File]::ReadAllBytes($filePath)
	$blobBody = @{
		content = [Convert]::ToBase64String($fileBytes)
		encoding = "base64"
	} | ConvertTo-Json -Compress
	$blob = Invoke-RestMethod `
		-Method Post `
		-Uri "$apiBase/git/blobs" `
		-Headers $headers `
		-Body $blobBody `
		-ContentType "application/json"
	$treeEntries += @{
		path = $path
		mode = $mode
		type = "blob"
		sha = $blob.sha
	}
}

$treeBody = @{
	base_tree = $parentCommit.tree.sha
	tree = $treeEntries
} | ConvertTo-Json -Depth 8 -Compress
$tree = Invoke-RestMethod `
	-Method Post `
	-Uri "$apiBase/git/trees" `
	-Headers $headers `
	-Body $treeBody `
	-ContentType "application/json"

$authorName = (Invoke-GitText show -s --format=%an $localCommit).Trim()
$authorEmail = (Invoke-GitText show -s --format=%ae $localCommit).Trim()
$authorDate = (Invoke-GitText show -s --format=%aI $localCommit).Trim()
$committerName = (Invoke-GitText show -s --format=%cn $localCommit).Trim()
$committerEmail = (Invoke-GitText show -s --format=%ce $localCommit).Trim()
$committerDate = (Invoke-GitText show -s --format=%cI $localCommit).Trim()
$message = ((Invoke-GitText show -s --format=%B $localCommit) -join "`n").TrimEnd()
$commitBody = @{
	message = $message
	tree = $tree.sha
	parents = @($remoteParent)
	author = @{
		name = $authorName
		email = $authorEmail
		date = $authorDate
	}
	committer = @{
		name = $committerName
		email = $committerEmail
		date = $committerDate
	}
} | ConvertTo-Json -Depth 8 -Compress
$apiCommit = Invoke-RestMethod `
	-Method Post `
	-Uri "$apiBase/git/commits" `
	-Headers $headers `
	-Body $commitBody `
	-ContentType "application/json"

$commitLines = Invoke-GitText cat-file commit $localCommit
$authorLine = ($commitLines | Select-String "^author ").Line
$committerLine = ($commitLines | Select-String "^committer ").Line
$rawCommit = "tree $($tree.sha)`nparent $remoteParent`n$authorLine`n$committerLine`n`n$message"
$temporaryFile = Join-Path `
	([IO.Path]::GetTempPath()) `
	("rds-commit-" + [guid]::NewGuid().ToString("N"))
[IO.File]::WriteAllText(
	$temporaryFile,
	$rawCommit,
	(New-Object Text.UTF8Encoding($false)))
try
{
	$hashArguments = @("hash-object", "-t", "commit", "-w", $temporaryFile)
	$apiObject = (Invoke-GitText -Arguments $hashArguments).Trim()
}
finally
{
	[IO.File]::Delete($temporaryFile)
}
if ($apiObject -ne $apiCommit.sha)
{
	throw "API commit mismatch: API $($apiCommit.sha), reconstructed $apiObject."
}

$referenceBody = @{
	sha = $apiCommit.sha
	force = $false
} | ConvertTo-Json -Compress
Invoke-RestMethod `
	-Method Patch `
	-Uri "$apiBase/git/refs/heads/$Branch" `
	-Headers $headers `
	-Body $referenceBody `
	-ContentType "application/json" | Out-Null

Invoke-GitText update-ref "refs/heads/$Branch" $apiCommit.sha $localCommit | Out-Null
Invoke-GitText update-ref $remoteReference $apiCommit.sha $remoteParent | Out-Null

[pscustomobject]@{
	SourceCommit = $localCommit
	PublishedCommit = $apiCommit.sha
	ParentCommit = $remoteParent
	ChangedFiles = $treeEntries.Count
}
