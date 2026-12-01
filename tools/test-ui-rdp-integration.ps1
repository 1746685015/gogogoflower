param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39210,
	[ValidateRange(1, 10)]
	[int]$Iterations = 3,
	[ValidateRange(1, 8)]
	[int]$ClientCount = 1,
	[ValidateRange(0, 3600)]
	[int]$ControlLeaseSeconds = 0,
	[switch]$TestTasks,
	[switch]$TestRdpBatch,
	[switch]$TestM6,
	[switch]$TestRelayRecovery,
	[ValidateSet("auto", "direct", "loopback")]
	[string]$ServerBackend = "auto",
	[ValidateSet("auto", "direct", "loopback")]
	[string]$ClientBackend = "auto",
	[ValidateSet("direct", "loopback", "")]
	[string]$ExpectedBackend = "",
	[switch]$SecondClientLoopback,
	[string]$EvidenceDirectory = ""
)

$ErrorActionPreference = "Stop"
if ($SecondClientLoopback -and $ClientCount -lt 2)
{
	throw "The Loopback override requires two Clients."
}
. (Join-Path $PSScriptRoot "relay-tls-test-helpers.ps1")

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Text;

public static class RDSRdpUiTestNative
{
	private const uint GW_OWNER = 4;

	[StructLayout(LayoutKind.Sequential)]
	private struct NativeRectangle
	{
		public int Left;
		public int Top;
		public int Right;
		public int Bottom;
	}

	private delegate bool EnumWindowsCallback(IntPtr window, IntPtr parameter);

	[DllImport("user32.dll")]
	private static extern bool EnumWindows(EnumWindowsCallback callback, IntPtr parameter);

	[DllImport("user32.dll")]
	private static extern bool EnumChildWindows(IntPtr parent, EnumWindowsCallback callback, IntPtr parameter);

	[DllImport("user32.dll")]
	private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);

	[DllImport("user32.dll", CharSet = CharSet.Unicode)]
	private static extern int GetClassName(IntPtr window, StringBuilder className, int maximumCount);
	[DllImport("user32.dll", CharSet = CharSet.Unicode)]
	private static extern int GetWindowText(IntPtr window, StringBuilder text, int maximumCount);
	[DllImport("user32.dll")]
	private static extern IntPtr GetWindow(IntPtr window, uint command);

	[DllImport("user32.dll")]
	private static extern IntPtr GetWindowLongPtr(IntPtr window, int index);

	[DllImport("user32.dll")]
	private static extern IntPtr GetDlgItem(IntPtr parent, int identifier);

	[DllImport("user32.dll", CharSet = CharSet.Unicode)]
	private static extern IntPtr SendMessageTimeout(
		IntPtr window,
		uint message,
		UIntPtr wordParameter,
		StringBuilder longParameter,
		uint flags,
		uint timeout,
		out UIntPtr result);

	[DllImport("user32.dll", CharSet = CharSet.Unicode)]
	private static extern IntPtr SendMessageTimeout(
		IntPtr window,
		uint message,
		UIntPtr wordParameter,
		string longParameter,
		uint flags,
		uint timeout,
		out UIntPtr result);

	[DllImport("user32.dll")]
	private static extern bool PostMessage(IntPtr window, uint message, IntPtr wordParameter, IntPtr longParameter);

	[DllImport("user32.dll")]
	private static extern bool GetWindowRect(IntPtr window, out NativeRectangle rectangle);

	[DllImport("user32.dll")]
	private static extern bool PrintWindow(IntPtr window, IntPtr deviceContext, uint flags);

	[DllImport("user32.dll")]
	private static extern bool SetProcessDPIAware();

	public static void EnableDpiAwareness()
	{
		SetProcessDPIAware();
	}

	public static IntPtr FindTopLevelWindow(uint expectedProcessId)
	{
		IntPtr result = IntPtr.Zero;
		EnumWindows(delegate(IntPtr window, IntPtr parameter)
		{
			uint processId;
			GetWindowThreadProcessId(window, out processId);
			if (processId != expectedProcessId)
				return true;
			result = window;
			return false;
		}, IntPtr.Zero);
		return result;
	}

	public static IntPtr FindConfirmation(IntPtr owner, string expectedTitle, string expectedText)
	{
		uint expectedProcessId;
		GetWindowThreadProcessId(owner, out expectedProcessId);
		IntPtr result = IntPtr.Zero;
		EnumWindows(delegate(IntPtr window, IntPtr parameter)
		{
			uint processId;
			GetWindowThreadProcessId(window, out processId);
			IntPtr dialogOwner = GetWindow(window, GW_OWNER);
			if (processId != expectedProcessId || ClassName(window) != "#32770"
				|| (dialogOwner != owner && dialogOwner != IntPtr.Zero))
				return true;
			StringBuilder title = new StringBuilder(128);
			GetWindowText(window, title, title.Capacity);
			if ((expectedTitle.Length > 0 && !String.Equals(title.ToString(), expectedTitle, StringComparison.Ordinal))
				|| !ReadAllText(window).Contains(expectedText))
				return true;
			result = window;
			return false;
		}, IntPtr.Zero);
		return result;
	}

	public static bool SetConnectionFields(IntPtr parent, string address, string port, string key)
	{
		IntPtr addressEdit = IntPtr.Zero;
		IntPtr portEdit = IntPtr.Zero;
		IntPtr keyEdit = IntPtr.Zero;
		EnumChildWindows(parent, delegate(IntPtr window, IntPtr parameter)
		{
			if (ClassName(window) != "Edit")
				return true;
			long style = GetWindowLongPtr(window, -16).ToInt64();
			if ((style & 0x0004L) != 0)
				return true;
			if ((style & 0x2000L) != 0)
				portEdit = window;
			else if ((style & 0x0020L) != 0)
				keyEdit = window;
			else if (addressEdit == IntPtr.Zero)
				addressEdit = window;
			return true;
		}, IntPtr.Zero);

		return addressEdit != IntPtr.Zero
			&& portEdit != IntPtr.Zero
			&& keyEdit != IntPtr.Zero
			&& SetControlText(addressEdit, address)
			&& SetControlText(portEdit, port)
			&& SetControlText(keyEdit, key);
	}

	public static bool ClickButton(IntPtr parent, int identifier)
	{
		IntPtr button = GetDlgItem(parent, identifier);
		if (button == IntPtr.Zero)
			return false;
		return PostMessage(
			parent,
			0x0111,
			new IntPtr(identifier),
			button);
	}

	public static bool SelectMenuItem(IntPtr parent, int identifier)
	{
		return PostMessage(parent, 0x0111, new IntPtr(identifier), IntPtr.Zero);
	}

	public static bool SetControlTextById(IntPtr parent, int identifier, string value)
	{
		IntPtr control = GetDlgItem(parent, identifier);
		return control != IntPtr.Zero && SetControlText(control, value);
	}

	public static string ReadAllText(IntPtr parent)
	{
		List<string> values = new List<string>();
		EnumChildWindows(parent, delegate(IntPtr window, IntPtr parameter)
		{
			StringBuilder className = new StringBuilder(32);
			GetClassName(window, className, className.Capacity);
			if (className.ToString() == "Edit" && (GetWindowLongPtr(window, -16).ToInt64() & 0x20L) != 0)
				return true;
			StringBuilder text = new StringBuilder(32768);
			UIntPtr result;
			IntPtr completed = SendMessageTimeout(
				window,
				0x000D,
				new UIntPtr((uint)text.Capacity),
				text,
				0x0002,
				100,
				out result);
			if (completed != IntPtr.Zero && text.Length > 0)
				values.Add(text.ToString());
			return true;
		}, IntPtr.Zero);
		return string.Join("\n", values.ToArray());
	}

	public static bool HasDescendantClass(IntPtr parent, string expectedClassName)
	{
		bool found = false;
		EnumChildWindows(parent, delegate(IntPtr window, IntPtr parameter)
		{
			if (ClassName(window) != expectedClassName)
				return true;
			found = true;
			return false;
		}, IntPtr.Zero);
		return found;
	}

	public static bool RequestClose(IntPtr window)
	{
		return PostMessage(window, 0x0010, IntPtr.Zero, IntPtr.Zero);
	}

	public static bool SaveWindowPng(IntPtr window, string path)
	{
		NativeRectangle rectangle;
		if (!GetWindowRect(window, out rectangle))
			return false;
		int width = rectangle.Right - rectangle.Left;
		int height = rectangle.Bottom - rectangle.Top;
		if (width <= 0 || height <= 0)
			return false;

		using (Bitmap bitmap = new Bitmap(width, height))
		using (Graphics graphics = Graphics.FromImage(bitmap))
		{
			IntPtr deviceContext = graphics.GetHdc();
			bool printed;
			try
			{
				printed = PrintWindow(window, deviceContext, 0x00000002);
			}
			finally
			{
				graphics.ReleaseHdc(deviceContext);
			}
			if (!printed)
				return false;
			bitmap.Save(path, ImageFormat.Png);
		}
		return true;
	}

	private static string ClassName(IntPtr window)
	{
		StringBuilder className = new StringBuilder(256);
		GetClassName(window, className, className.Capacity);
		return className.ToString();
	}

	private static bool SetControlText(IntPtr window, string text)
	{
		UIntPtr result;
		return SendMessageTimeout(
			window,
			0x000C,
			UIntPtr.Zero,
			text,
			0x0002,
			2000,
			out result) != IntPtr.Zero;
	}
}
'@ -ReferencedAssemblies System.Drawing

[RDSRdpUiTestNative]::EnableDpiAwareness()

function Wait-RDSWindow
{
	param([System.Diagnostics.Process]$Process)

	if (-not $Process.WaitForInputIdle(5000))
	{
		throw "UI process did not become idle: $($Process.Path)"
	}
	for ($attempt = 0; $attempt -lt 50; ++$attempt)
	{
		$window = [RDSRdpUiTestNative]::FindTopLevelWindow($Process.Id)
		if ($window -ne [IntPtr]::Zero)
		{
			return $window
		}
		Start-Sleep -Milliseconds 100
	}
	throw "UI process did not create a main window: $($Process.Path)"
}

function Wait-RDSText
{
	param(
		[IntPtr]$Window,
		[string]$Expected,
		[int]$TimeoutSeconds = 20
	)

	$deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
	do
	{
		$text = [RDSRdpUiTestNative]::ReadAllText($Window)
		if ($text.Contains($Expected))
		{
			return $true
		}
		Start-Sleep -Milliseconds 100
	}
	while ([DateTime]::UtcNow -lt $deadline)
	return $false
}

function Complete-RDSConfirmation
{
	param([IntPtr]$Owner, [string]$Title, [string]$ExpectedText, [int]$ButtonId)
	$deadline = [System.Diagnostics.Stopwatch]::StartNew()
	do
	{
		$dialog = [RDSRdpUiTestNative]::FindConfirmation($Owner, $Title, $ExpectedText)
		if ($dialog -ne [IntPtr]::Zero -and [RDSRdpUiTestNative]::ClickButton($dialog, $ButtonId))
		{
			Start-Sleep -Milliseconds 200
			if ([RDSRdpUiTestNative]::FindConfirmation($Owner, $Title, $ExpectedText) -eq [IntPtr]::Zero)
			{
				return
			}
		}
		else
		{
			Start-Sleep -Milliseconds 100
		}
	}
	while ($deadline.Elapsed.TotalSeconds -lt 10)
	throw "The Server did not complete the expected $Title dialog."
}

function Test-RDSM6Actions
{
	param([IntPtr]$Server, [IntPtr]$Client)
	[RDSRdpUiTestNative]::SelectMenuItem($Client, 2013) | Out-Null
	Complete-RDSConfirmation -Owner $Server -Title "Approve interactive terminal" `
		-ExpectedText "requests an interactive command shell" -ButtonId 6
	if (-not (Wait-RDSText -Window $Client -Expected "Interactive terminal approved."))
	{
		throw "The Client did not receive terminal approval."
	}
	foreach ($inputText in @("echo M6-ui-terminal", "exit"))
	{
		if (-not [RDSRdpUiTestNative]::SetControlTextById($Client, 1004, $inputText) -or
			-not [RDSRdpUiTestNative]::ClickButton($Client, 1003))
		{
			throw "Could not submit fixture terminal input."
		}
		if (-not (Wait-RDSText -Window $Client -Expected "Interactive terminal input submitted"))
		{
			throw "The Client did not submit terminal input."
		}
	}
	if (-not (Wait-RDSText -Window $Client -Expected "Interactive terminal finished with exit code 0") -or
		-not ([RDSRdpUiTestNative]::ReadAllText($Client).Contains("M6-ui-terminal")))
	{
		throw "The approved terminal did not return its output and exit status."
	}

	[RDSRdpUiTestNative]::SelectMenuItem($Client, 2006) | Out-Null
	Complete-RDSConfirmation -Owner $Server -Title "Approve diagnostic summary" `
		-ExpectedText "requests a bounded diagnostic summary" -ButtonId 6
	if (-not (Wait-RDSText -Window $Client -Expected "Approved diagnostic report (review before sharing with an AI tool)"))
	{
		throw "The approved diagnostic summary was not returned."
	}
	Complete-RDSConfirmation -Owner $Server -Title "Select diagnostic material" `
		-ExpectedText "You will choose the file explicitly." -ButtonId 7
	Write-Host "M6 UI terminal and approved diagnostic summary passed."
}

function Stop-RDSUiProcess
{
	param(
		[System.Diagnostics.Process]$Process,
		[IntPtr]$Window
	)

	if ($Process -eq $null -or $Process.HasExited)
	{
		return
	}
	[RDSRdpUiTestNative]::RequestClose($Window) | Out-Null
	if (-not $Process.WaitForExit(10000))
	{
		throw "UI process did not exit cleanly: $($Process.Path)"
	}
	if ($Process.ExitCode -ne 0)
	{
		throw "UI process exited with code $($Process.ExitCode): $($Process.Path)"
	}
}

function Start-RDSUiRelay
{
	param([string]$LogPrefix)
	$process = Start-Process -FilePath $relayExecutable -ArgumentList $relayArguments -PassThru -WindowStyle Hidden `
		-RedirectStandardOutput (Join-Path $resultDirectory "$LogPrefix-output.log") `
		-RedirectStandardError (Join-Path $resultDirectory "$LogPrefix-error.log")
	Start-Sleep -Milliseconds 500
	if ($process.HasExited)
	{
		throw "Relay exited while starting the UI test. See $resultDirectory."
	}
	return $process
}

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$serverExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\server-win32\$Configuration\remote_server.exe"
$clientExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\client-win32\$Configuration\remote_client.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\ui-rdp-$Port-$([Guid]::NewGuid().ToString('N'))"
$relayTarget = "./cmd/relay"
$relayArguments = @("-address", "127.0.0.1:$Port", "-pair-timeout", "30s")
if ($TestRelayRecovery)
{
	$relayTarget = "./cmd/kturn"
	$relayArguments = @("-control-address", "127.0.0.1:$Port", "-data-address", "127.0.0.1:0",
		"-data-public-address", "127.0.0.1:50033", "-pair-timeout", "30s")
}
$relayExecutable = Join-Path $resultDirectory "relay.exe"
$testKey = "405162738495a6b7c8d9eafb0c1d2e3f405162738495a6b7c8d9eafb0c1d2e3f"

if ((-not (Test-Path -LiteralPath $serverExecutable)) -or (-not (Test-Path -LiteralPath $clientExecutable)))
{
	throw "Build the Client and Server UI applications before running this test."
}

$goCommand = Get-Command go -ErrorAction Stop
New-Item -ItemType Directory -Path $resultDirectory -Force | Out-Null
$tlsMaterial = New-RDSRelayTestTlsMaterial `
	-GoExecutable $goCommand.Source `
	-RelayDirectory $relayDirectory `
	-OutputDirectory (Join-Path $resultDirectory "tls")
if ($TestRelayRecovery)
{
	$relayArguments += @("-tls-cert", $tlsMaterial.CertificatePath, "-tls-key", $tlsMaterial.PrivateKeyPath)
	$relayArguments = $relayArguments | ForEach-Object { '"' + $_ + '"' }
}
Push-Location $relayDirectory
try
{
	& $goCommand.Source build -o $relayExecutable $relayTarget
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
$previousTransportMode = $env:RDS_TRANSPORT_MODE
try
{
	$env:RELAY_TLS_CERT = $tlsMaterial.CertificatePath
	$env:RELAY_TLS_KEY = $tlsMaterial.PrivateKeyPath
	$env:RDS_RELAY_CERT_SHA256 = $tlsMaterial.Fingerprint
	if ($TestRelayRecovery)
	{
		$env:RDS_TRANSPORT_MODE = "tcp"
	}
	$relayProcess = Start-RDSUiRelay -LogPrefix "relay"

	for ($iteration = 1; $iteration -le $Iterations; ++$iteration)
	{
		$serverProcess = $null
		$clients = @()
		$serverWindow = [IntPtr]::Zero
		try
		{
			$applicationWindowStyle = if ([string]::IsNullOrWhiteSpace($EvidenceDirectory)) { "Hidden" } else { "Normal" }
			$previousControlLease = $env:RDS_CONTROL_LEASE_SECONDS
			$previousTaskAutoApprove = $env:RDS_TASK_AUTO_APPROVE
			$previousPairingTokenMaximumUses = $env:RDS_PAIRING_TOKEN_MAXIMUM_USES
			$previousBackend = $env:RDS_RDP_BACKEND
			if ($ControlLeaseSeconds -gt 0)
			{
				$env:RDS_CONTROL_LEASE_SECONDS = $ControlLeaseSeconds.ToString()
			}
			if ($TestTasks)
			{
				# The application must still prompt if the old test setting is inherited.
				$env:RDS_TASK_AUTO_APPROVE = "1"
			}
			$env:RDS_PAIRING_TOKEN_MAXIMUM_USES = $ClientCount.ToString()
			try
			{
				$env:RDS_RDP_BACKEND = $ServerBackend
				$serverProcess = Start-Process `
					-FilePath $serverExecutable `
					-PassThru `
					-WindowStyle $applicationWindowStyle
			}
			finally
			{
				Restore-RDSEnvironmentVariable -Name "RDS_RDP_BACKEND" -Value $previousBackend
				if ($null -eq $previousControlLease)
				{
					Remove-Item Env:RDS_CONTROL_LEASE_SECONDS -ErrorAction SilentlyContinue
				}
				else
				{
					$env:RDS_CONTROL_LEASE_SECONDS = $previousControlLease
				}
				if ($null -eq $previousTaskAutoApprove)
				{
					Remove-Item Env:RDS_TASK_AUTO_APPROVE -ErrorAction SilentlyContinue
				}
				else
				{
					$env:RDS_TASK_AUTO_APPROVE = $previousTaskAutoApprove
				}
				if ($null -eq $previousPairingTokenMaximumUses)
				{
					Remove-Item Env:RDS_PAIRING_TOKEN_MAXIMUM_USES -ErrorAction SilentlyContinue
				}
				else
				{
					$env:RDS_PAIRING_TOKEN_MAXIMUM_USES = $previousPairingTokenMaximumUses
				}
			}
			$serverWindow = Wait-RDSWindow -Process $serverProcess
			if ($TestRelayRecovery)
			{
				[RDSRdpUiTestNative]::SelectMenuItem($serverWindow, 2023) | Out-Null
				if (-not (Wait-RDSText -Window $serverWindow -Expected "Server can retry registration up to three times"))
				{
					throw "The Server did not enable Relay recovery."
				}
			}
			if (-not [RDSRdpUiTestNative]::SetConnectionFields(
				$serverWindow,
				"127.0.0.1",
				$Port.ToString(),
				$testKey))
			{
				throw "Could not populate Server connection fields."
			}
			[RDSRdpUiTestNative]::ClickButton($serverWindow, 1001) | Out-Null
			Write-Host "Waiting for Server registration in UI iteration $iteration."
			if (-not (Wait-RDSText -Window $serverWindow -Expected "Server registered"))
			{
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
				throw "Server did not register during UI iteration $iteration."
			}

			for ($clientIndex = 1; $clientIndex -le $ClientCount; ++$clientIndex)
			{
				try
				{
					$env:RDS_RDP_BACKEND = $ClientBackend
					$clientProcess = Start-Process -FilePath $clientExecutable -PassThru -WindowStyle $applicationWindowStyle
				}
				finally
				{
					Restore-RDSEnvironmentVariable -Name "RDS_RDP_BACKEND" -Value $previousBackend
				}
				$clientWindow = Wait-RDSWindow -Process $clientProcess
				$clients += @{
					Process = $clientProcess
					Window = $clientWindow
				}
				$backend = $ExpectedBackend
				if ($SecondClientLoopback -and $clientIndex -eq 2)
				{
					if (-not [RDSRdpUiTestNative]::SelectMenuItem($clientWindow, 2027) -or
						-not (Wait-RDSText -Window $clientWindow -Expected "RDP backend: Loopback for the next connection."))
					{
						throw "The Client session menu did not select Loopback."
					}
					$backend = "loopback"
				}
				if (-not [RDSRdpUiTestNative]::SetConnectionFields(
					$clientWindow,
					"127.0.0.1",
					$Port.ToString(),
					$testKey))
				{
					throw "Could not populate Client $clientIndex connection fields."
				}
				[RDSRdpUiTestNative]::ClickButton($clientWindow, 1001) | Out-Null
				Write-Host "Waiting for Client $clientIndex Viewer in UI iteration $iteration."
				if (-not (Wait-RDSText `
					-Window $clientWindow `
					-Expected "RDP Viewer connected" `
					-TimeoutSeconds 30))
				{
					Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
					Write-Host ([RDSRdpUiTestNative]::ReadAllText($clientWindow))
					throw "Client $clientIndex Viewer did not connect during UI iteration $iteration."
				}
				if (-not [RDSRdpUiTestNative]::HasDescendantClass($clientWindow, "AtlAxWin"))
				{
					throw "Client $clientIndex did not host the RDP Viewer ActiveX control."
				}
				if ($backend)
				{
					$expected = if ($backend -eq "direct") { "Direct COM" } else { "Loopback" }
					foreach ($window in @($serverWindow, $clientWindow))
					{
						if (-not ([RDSRdpUiTestNative]::ReadAllText($window).Contains("RDP backend: $expected.")))
						{
							throw "Endpoint did not record the negotiated $expected backend."
						}
					}
				}
			}

			$firstClient = $clients[0]
			[RDSRdpUiTestNative]::ClickButton($firstClient.Window, 1002) | Out-Null
			if (-not (Wait-RDSText -Window $serverWindow -Expected "requested control"))
			{
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($firstClient.Window))
				throw "Server did not receive the Client control request."
			}
			$controlApproved = $false
			for ($attempt = 0; $attempt -lt 20 -and -not $controlApproved; ++$attempt)
			{
				[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
				$controlApproved = Wait-RDSText `
					-Window $firstClient.Window `
					-Expected "request approved" `
					-TimeoutSeconds 1
			}
			if (-not $controlApproved)
			{
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($firstClient.Window))
				throw "Server could not approve keyboard and mouse control."
			}
			$serverText = [RDSRdpUiTestNative]::ReadAllText($serverWindow)
			$firstParticipantMatch = [regex]::Match(
				$serverText,
				"(Viewer-[0-9a-f]+) is the only interactive controller")
			if (-not $firstParticipantMatch.Success)
			{
				throw "Could not identify the first participant in the Server status."
			}
			$firstParticipant = $firstParticipantMatch.Groups[1].Value

			if ($TestRdpBatch)
			{
				$batchFile = Join-Path $resultDirectory "rdp-batch-$iteration.bat"
				Set-Content -LiteralPath $batchFile -Value "@echo off", "echo RDP-batch-verified" -Encoding Ascii
				$batchCommand = 'call "' + $batchFile + '"'
				if (-not [RDSRdpUiTestNative]::SetControlTextById($firstClient.Window, 1004, $batchCommand))
				{
					throw "Could not set the RDP batch command."
				}
				[RDSRdpUiTestNative]::SelectMenuItem($firstClient.Window, 2028) | Out-Null
				$approvalDeadline = [DateTime]::UtcNow.AddSeconds(8)
				do
				{
					$approval = [RDSRdpUiTestNative]::FindConfirmation($serverWindow, "", $batchCommand)
					if ($approval -ne [IntPtr]::Zero) { break }
					Start-Sleep -Milliseconds 100
				}
				while ([DateTime]::UtcNow -lt $approvalDeadline)
				if ($approval -eq [IntPtr]::Zero -or -not [RDSRdpUiTestNative]::ClickButton($firstClient.Window, 1003))
				{
					throw "Could not cancel a batch while the local approval dialog was open."
				}
				if (-not (Wait-RDSText -Window $firstClient.Window -Expected "command approval was cancelled or expired") -or
					[RDSRdpUiTestNative]::FindConfirmation($serverWindow, "", $batchCommand) -ne [IntPtr]::Zero -or
					[RDSRdpUiTestNative]::ReadAllText($firstClient.Window).Contains("Command output: RDP-batch-verified"))
				{
					throw "The pending batch did not cancel cleanly."
				}
				foreach ($decision in @(
					@{ Button = 7; Expected = "Command task rejected: the Server user denied this command" },
					@{ Button = 6; Expected = "Command output: RDP-batch-verified" }))
				{
					[RDSRdpUiTestNative]::SelectMenuItem($firstClient.Window, 2028) | Out-Null
					try
					{
						Complete-RDSConfirmation -Owner $serverWindow -Title "" -ExpectedText $batchCommand -ButtonId $decision.Button
					}
					catch
					{
						Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
						Write-Host ([RDSRdpUiTestNative]::ReadAllText($firstClient.Window))
						throw
					}
					if (-not (Wait-RDSText -Window $firstClient.Window -Expected $decision.Expected))
					{
						throw "The Client did not receive the RDP batch result."
					}
					if ($decision.Button -eq 7 -and
						[RDSRdpUiTestNative]::ReadAllText($firstClient.Window).Contains("Command output: RDP-batch-verified"))
					{
						throw "The denied RDP batch was executed."
					}
				}
				if (-not (Wait-RDSText -Window $firstClient.Window -Expected "Command task finished with exit code 0"))
				{
					throw "The approved RDP batch did not exit successfully."
				}
			}

			if ($ClientCount -ge 2)
			{
				$secondClient = $clients[1]
				[RDSRdpUiTestNative]::ClickButton($secondClient.Window, 1002) | Out-Null
				if (-not (Wait-RDSText -Window $secondClient.Window -Expected "request denied"))
				{
					throw "Second Client was not denied while the first controller was active."
				}
				$serverText = [RDSRdpUiTestNative]::ReadAllText($serverWindow)
				$secondParticipantMatch = [regex]::Match(
					$serverText,
					"(Viewer-[0-9a-f]+) requested control but another controller is active")
				if (-not $secondParticipantMatch.Success)
				{
					throw "Could not identify the second participant in the Server status."
				}
				$secondParticipant = $secondParticipantMatch.Groups[1].Value

				[RDSRdpUiTestNative]::ClickButton($firstClient.Window, 1002) | Out-Null
				if (-not (Wait-RDSText -Window $serverWindow -Expected "released control"))
				{
					throw "First Client did not release control."
				}
				[RDSRdpUiTestNative]::ClickButton($secondClient.Window, 1002) | Out-Null
				$secondApprovalText = "$secondParticipant requested control; approval is required."
				if (-not (Wait-RDSText -Window $serverWindow -Expected $secondApprovalText))
				{
					throw "Second Client control request did not enter the approval state."
				}
				$secondApproved = $false
				for ($attempt = 0; $attempt -lt 20 -and -not $secondApproved; ++$attempt)
				{
					[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
					$secondApproved = Wait-RDSText `
						-Window $secondClient.Window `
						-Expected "request approved" `
						-TimeoutSeconds 1
				}
				if (-not $secondApproved)
				{
					Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
					Write-Host ([RDSRdpUiTestNative]::ReadAllText($secondClient.Window))
					throw "Second Client did not receive control after the first released it."
				}

				Stop-RDSUiProcess `
					-Process $secondClient.Process `
					-Window $secondClient.Window
				if (-not (Wait-RDSText -Window $serverWindow -Expected "participant disconnected"))
				{
					throw "Server did not observe the second Client disconnect."
				}
				if ($firstClient.Process.HasExited -or -not [RDSRdpUiTestNative]::HasDescendantClass(
					$firstClient.Window,
					"AtlAxWin"))
				{
					throw "First Client did not remain connected after the controller exited."
				}

				$firstRequestText = "$firstParticipant requested control; approval is required."
				$previousRequestCount = [regex]::Matches(
					[RDSRdpUiTestNative]::ReadAllText($serverWindow),
					[regex]::Escape($firstRequestText)).Count
				[RDSRdpUiTestNative]::ClickButton($firstClient.Window, 1002) | Out-Null
				$firstRequestRepeated = $false
				for ($attempt = 0; $attempt -lt 100 -and -not $firstRequestRepeated; ++$attempt)
				{
					$currentRequestCount = [regex]::Matches(
						[RDSRdpUiTestNative]::ReadAllText($serverWindow),
						[regex]::Escape($firstRequestText)).Count
					$firstRequestRepeated = $currentRequestCount -gt $previousRequestCount
					if (-not $firstRequestRepeated)
					{
						Start-Sleep -Milliseconds 100
					}
				}
				if (-not $firstRequestRepeated)
				{
					throw "Control was not available after the active controller disconnected."
				}

				$previousApprovalCount = [regex]::Matches(
					[RDSRdpUiTestNative]::ReadAllText($firstClient.Window),
					"request approved").Count
				$firstApprovedAgain = $false
				for ($attempt = 0; $attempt -lt 20 -and -not $firstApprovedAgain; ++$attempt)
				{
					[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
					$currentApprovalCount = [regex]::Matches(
						[RDSRdpUiTestNative]::ReadAllText($firstClient.Window),
						"request approved").Count
					$firstApprovedAgain = $currentApprovalCount -gt $previousApprovalCount
					if (-not $firstApprovedAgain)
					{
						Start-Sleep -Milliseconds 100
					}
				}
				if (-not $firstApprovedAgain)
				{
					throw "First Client could not obtain control after the controller disconnected."
				}
				if ($ControlLeaseSeconds -gt 0)
				{
					if (-not (Wait-RDSText `
						-Window $serverWindow `
						-Expected "control lease expired" `
						-TimeoutSeconds ($ControlLeaseSeconds + 5)))
					{
						throw "Server did not revoke the remaining Client after the control lease expired."
					}
				}
				else
				{
					[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
				}
				if (-not (Wait-RDSText -Window $firstClient.Window -Expected "revoked control"))
				{
					throw "Server could not revoke the remaining Client control."
				}
			}
			else
			{
				if ($ControlLeaseSeconds -gt 0)
				{
					if (-not (Wait-RDSText `
						-Window $serverWindow `
						-Expected "control lease expired" `
						-TimeoutSeconds ($ControlLeaseSeconds + 5)))
					{
						throw "Server did not revoke control after the lease expired."
					}
				}
				else
				{
					[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
				}
				if (-not (Wait-RDSText -Window $firstClient.Window -Expected "revoked control"))
				{
					throw "Server could not revoke control and return the Viewer to view-only mode."
				}
			}
			if ($TestTasks)
			{
				$decisions = @(
					@{ Command = "echo M5-ui-denied"; Button = 7; Expected = "Command task rejected: the Server user denied this command" },
					@{ Command = "echo M5-ui-command"; Button = 6; Expected = "Command task finished with exit code 0" }
				)
				foreach ($decision in $decisions)
				{
					if (-not [RDSRdpUiTestNative]::SetControlTextById($firstClient.Window, 1004, $decision.Command))
					{
						throw "Could not populate the Client command field."
					}
					[RDSRdpUiTestNative]::ClickButton($firstClient.Window, 1003) | Out-Null
					Complete-RDSConfirmation -Owner $serverWindow -Title "Approve remote command" `
						-ExpectedText $decision.Command -ButtonId $decision.Button
					if (-not (Wait-RDSText -Window $firstClient.Window -Expected $decision.Expected -TimeoutSeconds 15))
					{
						throw "The Client did not receive the expected command approval result."
					}
				}
				$output = [RDSRdpUiTestNative]::ReadAllText($firstClient.Window)
				if (-not $output.Contains("Command output: M5-ui-command") -or $output.Contains("Command output: M5-ui-denied"))
				{
					throw "The command output did not match the approval decisions."
				}
			}
			if ($TestM6)
			{
				Test-RDSM6Actions -Server $serverWindow -Client $firstClient.Window
			}
			if ($TestRelayRecovery)
			{
				Stop-Process -InputObject $relayProcess -Force
				if (-not $relayProcess.WaitForExit(5000))
				{
					throw "The test Relay did not exit."
				}
				$relayProcess = Start-RDSUiRelay -LogPrefix "relay-restarted-$iteration"
				if (-not (Wait-RDSText -Window $serverWindow -Expected "Relay registration recovered. Share the fresh token") -or
					-not (Wait-RDSText -Window $firstClient.Window -Expected "Relay connection closed."))
				{
					throw "Relay restart did not close the old Viewer and recover registration."
				}
				if (-not [RDSRdpUiTestNative]::SetConnectionFields($firstClient.Window, "127.0.0.1", $Port.ToString(), $testKey))
				{
					throw "Could not configure the old-token retry."
				}
				[RDSRdpUiTestNative]::ClickButton($firstClient.Window, 1001) | Out-Null
				if (-not (Wait-RDSText -Window $firstClient.Window -Expected "SERVER_UNAVAILABLE"))
				{
					throw "The previous token was not rejected after Relay restart."
				}
				Write-Host "kturn process restart ended the previous Viewer, recovered Server registration and rejected the old token."
			}
			if ($iteration -eq 1 -and -not [string]::IsNullOrWhiteSpace($EvidenceDirectory))
			{
				$resolvedEvidenceDirectory = [System.IO.Path]::GetFullPath($EvidenceDirectory)
				New-Item -ItemType Directory -Path $resolvedEvidenceDirectory -Force | Out-Null
				$serverEvidence = Join-Path $resolvedEvidenceDirectory "m3-server-permission.png"
				$clientEvidence = Join-Path $resolvedEvidenceDirectory "m3-client-viewer.png"
				if ($ClientCount -ge 2)
				{
					$serverEvidence = Join-Path $resolvedEvidenceDirectory "m4-server-multi-client.png"
					$clientEvidence = Join-Path $resolvedEvidenceDirectory "m4-client-controller.png"
				}
				if ($TestTasks)
				{
					$serverEvidence = Join-Path $resolvedEvidenceDirectory "m5-server-task-approval.png"
					$clientEvidence = Join-Path $resolvedEvidenceDirectory "m5-client-task-result.png"
				}
				$serverCaptured = [RDSRdpUiTestNative]::SaveWindowPng($serverWindow, $serverEvidence)
				$clientCaptured = [RDSRdpUiTestNative]::SaveWindowPng($clients[0].Window, $clientEvidence)
				if ((-not $serverCaptured) -or (-not $clientCaptured))
				{
					throw "Could not capture UI integration evidence."
				}
				Write-Host "Saved UI integration evidence to $resolvedEvidenceDirectory."
			}

			foreach ($client in $clients)
			{
				Stop-RDSUiProcess -Process $client.Process -Window $client.Window
			}
			Stop-RDSUiProcess -Process $serverProcess -Window $serverWindow
			Write-Host "UI RDP integration iteration $iteration passed."
		}
		finally
		{
			foreach ($client in $clients)
			{
				if ($client.Process -ne $null -and -not $client.Process.HasExited)
				{
					Stop-Process -Id $client.Process.Id -Force
				}
			}
			if ($serverProcess -ne $null -and -not $serverProcess.HasExited)
			{
				Stop-Process -Id $serverProcess.Id -Force
			}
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
	Restore-RDSEnvironmentVariable -Name "RDS_TRANSPORT_MODE" -Value $previousTransportMode
}

Write-Host "UI RDP integration passed $Iterations iteration(s) for windows-$Architecture $Configuration."
