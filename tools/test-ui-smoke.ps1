param(
	[ValidateSet("x64", "x86")]
	[string]$Architecture = "x64",
	[ValidateSet("Debug", "Release")]
	[string]$Configuration = "Debug",
	[ValidateRange(5, 60)]
	[int]$ExitTimeoutSeconds = 15,
	[string]$ApplicationDirectory = ""
)

$ErrorActionPreference = "Stop"

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class RDSWindowTestNative
{
	private delegate bool EnumWindowsCallback(IntPtr window, IntPtr parameter);

	[DllImport("user32.dll")]
	private static extern bool EnumWindows(EnumWindowsCallback callback, IntPtr parameter);

	[DllImport("user32.dll")]
	private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);

	[DllImport("user32.dll", CharSet = CharSet.Unicode)]
	private static extern int GetClassName(IntPtr window, StringBuilder className, int maximum);

	[DllImport("user32.dll", CharSet = CharSet.Unicode)]
	private static extern int GetWindowText(IntPtr window, StringBuilder title, int maximum);

	[DllImport("user32.dll")]
	private static extern IntPtr GetMenu(IntPtr window);

	[DllImport("user32.dll")]
	private static extern uint GetMenuState(IntPtr menu, uint identifier, uint flags);

	[DllImport("user32.dll")]
	private static extern bool PostMessage(IntPtr window, uint message, IntPtr wordParameter, IntPtr longParameter);

	public static IntPtr FindTopLevelWindow(uint expectedProcessId)
	{
		IntPtr result = IntPtr.Zero;
		EnumWindows(delegate(IntPtr window, IntPtr parameter)
		{
			uint processId;
			GetWindowThreadProcessId(window, out processId);
			if (processId != expectedProcessId)
				return true;
			var className = new StringBuilder(256);
			if (GetClassName(window, className, className.Capacity) == 0
				|| className.ToString() != "RDSRelayApplicationWindow")
				return true;
			result = window;
			return false;
		}, IntPtr.Zero);
		return result;
	}

	public static bool HasExpectedPrivilegeControls(IntPtr window, bool server)
	{
		var title = new StringBuilder(256);
		if (GetWindowText(window, title, title.Capacity) == 0)
			return false;
		bool elevated = title.ToString().EndsWith("[Administrator]", StringComparison.Ordinal);
		bool standard = title.ToString().EndsWith("[Standard privileges]", StringComparison.Ordinal);
		uint state = GetMenuState(GetMenu(window), 2022, 0);
		return (elevated || standard) && state != uint.MaxValue
			&& ((state & 3) == 0) == (server && standard);
	}

	public static string DescribePrivilegeControls(IntPtr window)
	{
		var title = new StringBuilder(256);
		GetWindowText(window, title, title.Capacity);
		return title.ToString() + "; restart menu state=" + GetMenuState(GetMenu(window), 2022, 0);
	}

	public static bool RequestClose(IntPtr window)
	{
		const uint closeMessage = 0x0010;
		return PostMessage(window, closeMessage, IntPtr.Zero, IntPtr.Zero);
	}
}
'@

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$applicationPaths = @(
	"out\build\windows-$Architecture\client-win32\$Configuration\remote_client.exe",
	"out\build\windows-$Architecture\server-win32\$Configuration\remote_server.exe"
)
if ($ApplicationDirectory -ne "")
{
	$applicationPaths = @(
		(Join-Path $ApplicationDirectory "remote_client.exe"),
		(Join-Path $ApplicationDirectory "remote_server.exe")
	)
}

foreach ($relativePath in $applicationPaths)
{
	$applicationPath = if ([IO.Path]::IsPathRooted($relativePath)) { $relativePath } else { Join-Path $repositoryRoot $relativePath }
	if (-not (Test-Path -LiteralPath $applicationPath))
	{
		throw "UI application was not built: $applicationPath"
	}

	$applicationProcess = $null
	try
	{
		$applicationProcess = Start-Process `
			-FilePath $applicationPath `
			-PassThru `
			-WindowStyle Hidden
		$applicationProcessHandle = $applicationProcess.Handle
		if (-not $applicationProcess.WaitForInputIdle(5000))
		{
			throw "UI application did not become idle: $applicationPath"
		}

		$windowHandle = [IntPtr]::Zero
		for ($attempt = 0; $attempt -lt 50 -and $windowHandle -eq [IntPtr]::Zero; ++$attempt)
		{
			$windowHandle = [RDSWindowTestNative]::FindTopLevelWindow($applicationProcess.Id)
			if ($windowHandle -eq [IntPtr]::Zero)
			{
				Start-Sleep -Milliseconds 100
			}
		}
		if ($windowHandle -eq [IntPtr]::Zero)
		{
			throw "UI application did not create a main window: $applicationPath"
		}
		$isServer = [IO.Path]::GetFileName($applicationPath) -eq "remote_server.exe"
		$privilegeControlsReady = $false
		for ($attempt = 0; $attempt -lt 50; ++$attempt)
		{
			$privilegeControlsReady = [RDSWindowTestNative]::HasExpectedPrivilegeControls($windowHandle, $isServer)
			if ($privilegeControlsReady) { break }
			Start-Sleep -Milliseconds 100
		}
		if (-not $privilegeControlsReady)
		{
			throw "UI privilege controls were incorrect: $applicationPath; $([RDSWindowTestNative]::DescribePrivilegeControls($windowHandle))"
		}
		if (-not [RDSWindowTestNative]::RequestClose($windowHandle))
		{
			throw "UI application rejected the close request: $applicationPath"
		}
		if (-not $applicationProcess.WaitForExit($ExitTimeoutSeconds * 1000))
		{
			throw "UI application did not exit within $ExitTimeoutSeconds seconds: $applicationPath"
		}
		if ($applicationProcess.ExitCode -ne 0)
		{
			throw "UI application exited with code $($applicationProcess.ExitCode): $applicationPath"
		}
	}
	finally
	{
		if ($applicationProcess -ne $null -and -not $applicationProcess.HasExited)
		{
			Stop-Process -Id $applicationProcess.Id -Force
		}
	}
}

Write-Host "UI smoke test passed for windows-$Architecture $Configuration."
