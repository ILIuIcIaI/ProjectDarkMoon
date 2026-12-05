param([string]$Exe, [string]$Arguments, [int]$TimeoutSeconds = 600)
# Starts the program with the given arguments on its own invisible desktop and waits until it ends, so tests
# that open the main window (for example "--run --screenshot file --wait seconds") never show on the user's screen.
# --mute is always added: a hidden run is a test run, so it plays no sound, does not write settings.ini and leaves
# the Windows key settings alone.
# The script exits with 1 when the program could not be started, with 2 when it ran out of time, and otherwise with
# the program's own exit code (0 when it ended normally, 3 after a fault in the game); that code is also printed.
Add-Type -TypeDefinition @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class H {
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] public struct SI {
    public int cb; public string reserved; public string desktop; public string title; public int x, y, w, h, xc, yc, fill, flags;
    public short show, r2; public IntPtr r3, stdin, stdout, stderr; }
  [StructLayout(LayoutKind.Sequential)] public struct PI { public IntPtr process, thread; public int pid, tid; }
  [DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern IntPtr CreateDesktopW(string n, IntPtr a, IntPtr b, uint f, uint acc, IntPtr sa);
  [DllImport("user32.dll")] public static extern bool CloseDesktop(IntPtr d);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool CreateProcessW(string app, string cmd, IntPtr pa, IntPtr ta, bool inh, uint flags, IntPtr env, string dir, ref SI si, out PI pi);
  [DllImport("kernel32.dll")] public static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll")] public static extern bool GetExitCodeProcess(IntPtr h, out uint code);
  [DllImport("kernel32.dll")] public static extern bool TerminateProcess(IntPtr h, uint code);
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumDesktopWindows(IntPtr d, EnumProc f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static IntPtr MainWindow(IntPtr desk, int pid) {
    IntPtr found = IntPtr.Zero;
    EnumDesktopWindows(desk, (h, l) => { int p; GetWindowThreadProcessId(h, out p); var s = new StringBuilder(64); GetClassNameW(h, s, 64);
      if (p == pid && s.ToString() == "ProjectDarkMoonMain") { found = h; return false; } return true; }, IntPtr.Zero);
    return found;
  }
}
"@
$deskName = "gmhidden" + [Guid]::NewGuid().ToString("N").Substring(0, 8)
$desk = [H]::CreateDesktopW($deskName, [IntPtr]::Zero, [IntPtr]::Zero, 0, 0x10000000, [IntPtr]::Zero)
if ($desk -eq [IntPtr]::Zero) { "start failed: no desktop"; exit 1 }
$si = New-Object H+SI
$si.cb = [Runtime.InteropServices.Marshal]::SizeOf($si)
$si.desktop = $deskName
$pi = New-Object H+PI
$dir = Split-Path $Exe
if (-not [H]::CreateProcessW($Exe, "`"$Exe`" --mute $Arguments", [IntPtr]::Zero, [IntPtr]::Zero, $false, 0, [IntPtr]::Zero, $dir, [ref]$si, [ref]$pi)) { "start failed"; [H]::CloseDesktop($desk) | Out-Null; exit 1 }
$timedOut = [H]::WaitForSingleObject($pi.process, [uint32]($TimeoutSeconds * 1000)) -ne 0
if ($timedOut) {
  "timed out"
  # Closed through its main window first, as the player would close it, so the game is stopped properly; killed only
  # when that does not end it within 15 seconds.
  $main = [H]::MainWindow($desk, $pi.pid)
  if ($main -ne [IntPtr]::Zero) { [H]::PostMessageW($main, 0x10, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null }  # WM_CLOSE
  if ($main -eq [IntPtr]::Zero -or [H]::WaitForSingleObject($pi.process, 15000) -ne 0) {
    [H]::TerminateProcess($pi.process, 9) | Out-Null
    [H]::WaitForSingleObject($pi.process, 5000) | Out-Null
    "terminated"
  }
}
$code = 0
[H]::GetExitCodeProcess($pi.process, [ref]$code) | Out-Null
"exit $code"
[H]::CloseDesktop($desk) | Out-Null
if ($timedOut) { exit 2 }
# Windows exit codes are unsigned (a killed program can end with 0xFFFFFFFF); exit takes a signed int.
if ([int64]$code -gt [int]::MaxValue) { $code = [int64]$code - 4294967296 }
exit [int]$code
