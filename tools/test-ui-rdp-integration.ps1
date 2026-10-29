param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(1024, 65535)]
	[int]$Port = 39210,
	[ValidateRange(1, 10)]
	[int]$Iterations = 3,
	[string]$EvidenceDirectory = ""
)

$ErrorActionPreference = "Stop"

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
using System.Text;

public static class RDSRdpUiTestNative
{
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

	public static string ReadAllText(IntPtr parent)
	{
		List<string> values = new List<string>();
		EnumChildWindows(parent, delegate(IntPtr window, IntPtr parameter)
		{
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

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$relayDirectory = Join-Path $repositoryRoot "relay-go"
$relayExecutable = Join-Path $relayDirectory "relay.exe"
$serverExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\server-win32\$Configuration\remote_server.exe"
$clientExecutable = Join-Path $repositoryRoot "out\build\windows-$Architecture\client-win32\$Configuration\remote_client.exe"
$resultDirectory = Join-Path $repositoryRoot "out\test-results\ui-rdp"
$relayOutput = Join-Path $resultDirectory "relay-output.log"
$relayError = Join-Path $resultDirectory "relay-error.log"
$testKey = "m3-ui-rdp-integration"

if ((-not (Test-Path -LiteralPath $serverExecutable)) -or (-not (Test-Path -LiteralPath $clientExecutable)))
{
	throw "Build the Client and Server UI applications before running this test."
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
		throw "Go Relay exited before the UI integration test started."
	}

	for ($iteration = 1; $iteration -le $Iterations; ++$iteration)
	{
		$serverProcess = $null
		$clientProcess = $null
		$serverWindow = [IntPtr]::Zero
		$clientWindow = [IntPtr]::Zero
		try
		{
			$applicationWindowStyle = if ([string]::IsNullOrWhiteSpace($EvidenceDirectory)) { "Hidden" } else { "Normal" }
			$serverProcess = Start-Process -FilePath $serverExecutable -PassThru -WindowStyle $applicationWindowStyle
			$serverWindow = Wait-RDSWindow -Process $serverProcess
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

			$clientProcess = Start-Process -FilePath $clientExecutable -PassThru -WindowStyle $applicationWindowStyle
			$clientWindow = Wait-RDSWindow -Process $clientProcess
			if (-not [RDSRdpUiTestNative]::SetConnectionFields(
				$clientWindow,
				"127.0.0.1",
				$Port.ToString(),
				$testKey))
			{
				throw "Could not populate Client connection fields."
			}
			[RDSRdpUiTestNative]::ClickButton($clientWindow, 1001) | Out-Null
			Write-Host "Waiting for Client Viewer in UI iteration $iteration."
			if (-not (Wait-RDSText -Window $clientWindow -Expected "RDP Viewer connected" -TimeoutSeconds 30))
			{
				throw "Client Viewer did not connect during UI iteration $iteration."
			}
			if (-not [RDSRdpUiTestNative]::HasDescendantClass($clientWindow, "AtlAxWin"))
			{
				throw "Client did not host the RDP Viewer ActiveX control."
			}

			$controlApproved = $false
			for ($attempt = 0; $attempt -lt 20 -and -not $controlApproved; ++$attempt)
			{
				[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
				$controlApproved = Wait-RDSText `
					-Window $serverWindow `
					-Expected "control approved" `
					-TimeoutSeconds 1
			}
			if (-not $controlApproved)
			{
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($serverWindow))
				Write-Host ([RDSRdpUiTestNative]::ReadAllText($clientWindow))
				throw "Server could not approve keyboard and mouse control."
			}
			[RDSRdpUiTestNative]::ClickButton($serverWindow, 1002) | Out-Null
			if (-not (Wait-RDSText -Window $serverWindow -Expected "control paused"))
			{
				throw "Server could not return the Viewer to view-only mode."
			}
			if ($iteration -eq 1 -and -not [string]::IsNullOrWhiteSpace($EvidenceDirectory))
			{
				$resolvedEvidenceDirectory = [System.IO.Path]::GetFullPath($EvidenceDirectory)
				New-Item -ItemType Directory -Path $resolvedEvidenceDirectory -Force | Out-Null
				$serverEvidence = Join-Path $resolvedEvidenceDirectory "m3-server-permission.png"
				$clientEvidence = Join-Path $resolvedEvidenceDirectory "m3-client-viewer.png"
				$serverCaptured = [RDSRdpUiTestNative]::SaveWindowPng($serverWindow, $serverEvidence)
				$clientCaptured = [RDSRdpUiTestNative]::SaveWindowPng($clientWindow, $clientEvidence)
				if ((-not $serverCaptured) -or (-not $clientCaptured))
				{
					throw "Could not capture M3 UI evidence."
				}
				Write-Host "Saved M3 UI evidence to $resolvedEvidenceDirectory."
			}

			Stop-RDSUiProcess -Process $clientProcess -Window $clientWindow
			Stop-RDSUiProcess -Process $serverProcess -Window $serverWindow
			Write-Host "UI RDP integration iteration $iteration passed."
		}
		finally
		{
			if ($clientProcess -ne $null -and -not $clientProcess.HasExited)
			{
				Stop-Process -Id $clientProcess.Id -Force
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
}

Write-Host "UI RDP integration passed $Iterations iteration(s) for windows-$Architecture $Configuration."
