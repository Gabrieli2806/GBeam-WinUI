# Captures the GBeam window to a PNG (for checking the design). Dev tooling.
param([string]$Out = (Join-Path $PSScriptRoot '..\spike\runs\window.png'))
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class Win { [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware(); }
"@
[void][Win]::SetProcessDPIAware()
$p = Get-Process GBeam.Windows -ErrorAction Stop | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
[void][Win]::ShowWindow($p.MainWindowHandle, 9); [void][Win]::SetForegroundWindow($p.MainWindowHandle); Start-Sleep -Milliseconds 700
$rect = New-Object Win+RECT; [void][Win]::GetWindowRect($p.MainWindowHandle, [ref]$rect)
$w = $rect.R - $rect.L; $h = $rect.B - $rect.T
$bmp = New-Object System.Drawing.Bitmap $w, $h; $g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($rect.L, $rect.T, 0, 0, (New-Object System.Drawing.Size $w, $h))
$half = New-Object System.Drawing.Bitmap $bmp, ([int]($w/2)), ([int]($h/2)); $half.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
"$Out ($w x $h)"
