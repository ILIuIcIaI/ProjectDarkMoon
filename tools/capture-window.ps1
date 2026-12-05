# Saves a PNG of a top-level window, found by window class (the program's main window by default; ProjectDarkMoonSecond
# is the bottom screen's own window) and optionally a title substring. Used for progress screenshots.
param([string]$Class = "ProjectDarkMoonMain", [string]$Title = "", [Parameter(Mandatory)][string]$Out)
Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Text;
public class CaptureWin {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassName(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr h, int a, out RECT r, int n);
  public struct RECT { public int L, T, R, B; }
  public static IntPtr Find(string cls, string t) {
    IntPtr found = IntPtr.Zero;
    EnumWindows((h, l) => {
      if (!IsWindowVisible(h)) return true;
      var c = new StringBuilder(256); GetClassName(h, c, 256);
      if (cls.Length > 0 && c.ToString() != cls) return true;
      var s = new StringBuilder(256); GetWindowText(h, s, 256);
      if (t.Length > 0 && !s.ToString().Contains(t)) return true;
      found = h; return false; }, IntPtr.Zero);
    return found;
  }
}
"@
[CaptureWin]::SetProcessDPIAware() | Out-Null
$h = [CaptureWin]::Find($Class, $Title)
if ($h -eq [IntPtr]::Zero) { Write-Error "Window not found: class '$Class' title '$Title'"; exit 1 }
$r = New-Object CaptureWin+RECT
[CaptureWin]::GetWindowRect($h, [ref]$r) | Out-Null
$bmp = New-Object Drawing.Bitmap ($r.R - $r.L), ($r.B - $r.T)
$g = [Drawing.Graphics]::FromImage($bmp)
$dc = $g.GetHdc()
[CaptureWin]::PrintWindow($h, $dc, 2) | Out-Null
$g.ReleaseHdc($dc)
# Crop away the invisible resize border that Windows includes in the window rectangle.
$v = New-Object CaptureWin+RECT
[CaptureWin]::DwmGetWindowAttribute($h, 9, [ref]$v, 16) | Out-Null
$crop = New-Object Drawing.Rectangle ($v.L - $r.L), ($v.T - $r.T), ($v.R - $v.L), ($v.B - $v.T)
$bmp = $bmp.Clone($crop, $bmp.PixelFormat)
$bmp.Save($Out, [Drawing.Imaging.ImageFormat]::Png)
"$($bmp.Width)x$($bmp.Height) -> $Out"
