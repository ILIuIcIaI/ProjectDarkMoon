# Takes the README pictures (docs/screenshots) of Project Dark Moon's own windows on an invisible desktop with
# PrintWindow, so nothing shows on the screen. No game pictures: the program is shown before the game starts, so both
# screens are black.
#   shots.ps1 [-Exe <ProjectDarkMoon.exe>] [-Out <folder>] [-Rom <your cartridge image> | -Game <imported game folder>]
#             [-Toolchain <llvm-mingw folder>]
# Each picture is taken from a copy of the program in %TEMP%, which is deleted afterwards. Without -Rom or -Game only
# the Screen Layout Config window is taken; with -Rom the copy imports the game (--import-to), with -Game it uses a game
# that is already imported (userdata\game) through a link, without writing into it. Then the copy is started to build its
# game module, and the Preparing the Game window is taken while it compiles (it is closed after about 35 seconds,
# which cancels the build). The compiler: -Toolchain, else the newest llvm-mingw in _toolchain.
param([string]$Exe = "$PSScriptRoot\..\build\ProjectDarkMoon.exe", [string]$Out = "$PSScriptRoot\..\docs\screenshots",
      [string]$Rom, [string]$Game, [string]$Toolchain)
$ErrorActionPreference = 'Stop'
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @"
using System;
using System.Text;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class W {
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] public struct SI {
    public int cb; public string reserved; public string desktop; public string title; public int x, y, w, h, xc, yc, fill, flags;
    public short show, r2; public IntPtr r3, stdin, stdout, stderr; }
  [StructLayout(LayoutKind.Sequential)] public struct PI { public IntPtr process, thread; public int pid, tid; }
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
  [DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern IntPtr CreateDesktopW(string n, IntPtr a, IntPtr b, uint f, uint acc, IntPtr sa);
  [DllImport("user32.dll")] public static extern bool CloseDesktop(IntPtr d);
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool CreateProcessW(string app, string cmd, IntPtr pa, IntPtr ta, bool inh, uint flags, IntPtr env, string dir, ref SI si, out PI pi);
  [DllImport("kernel32.dll")] public static extern bool TerminateProcess(IntPtr h, uint code);
  [DllImport("kernel32.dll")] public static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("kernel32.dll")] public static extern bool GetExitCodeProcess(IntPtr h, out uint code);
  [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumDesktopWindows(IntPtr d, EnumProc f, IntPtr l);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  public static string Class(IntPtr h) { var s = new StringBuilder(256); GetClassNameW(h, s, 256); return s.ToString(); }
  public static string Text(IntPtr h) { var s = new StringBuilder(256); GetWindowTextW(h, s, 256); return s.ToString(); }
  // The process's visible top-level window with this class ("" = any) whose title contains title ("" = any).
  public static IntPtr Find(IntPtr desk, int pid, string cls, string title) {
    IntPtr f = IntPtr.Zero;
    EnumDesktopWindows(desk, (h, l) => { int p; GetWindowThreadProcessId(h, out p);
      if (p == pid && IsWindowVisible(h) && (cls.Length == 0 || Class(h) == cls) && (title.Length == 0 || Text(h).Contains(title))) { f = h; return false; }
      return true; }, IntPtr.Zero);
    return f;
  }
  // Measured and drawn in real pixels (per-monitor aware), whatever the display scaling and PowerShell's own DPI mode.
  // The window rectangle includes Windows' invisible resize borders (left, right and bottom), which PrintWindow draws
  // black: the picture is cut to the sides and the bottom of the client area, with the whole title bar kept.
  public static string Shot(IntPtr h, string file) {
    IntPtr old = SetThreadDpiAwarenessContext((IntPtr)(-4));
    try {
      RECT r; GetWindowRect(h, out r); int w = r.R - r.L, hh = r.B - r.T; if (w <= 0 || hh <= 0) return "empty rect";
      RECT c; POINT o = new POINT(); GetClientRect(h, out c); ClientToScreen(h, ref o);
      int left = o.X - r.L, right = o.X + c.R - r.L, bottom = o.Y + c.B - r.T;
      if (left < 0 || right > w || right <= left || bottom > hh || bottom <= 0) { left = 0; right = w; bottom = hh; }
      using (var bmp = new Bitmap(w, hh, PixelFormat.Format32bppArgb)) {
        using (var g = Graphics.FromImage(bmp)) { IntPtr dc = g.GetHdc(); bool ok = PrintWindow(h, dc, 2); g.ReleaseHdc(dc); if (!ok) return "PrintWindow failed"; }
        using (var cut = bmp.Clone(new Rectangle(left, 0, right - left, bottom), bmp.PixelFormat)) { cut.Save(file, ImageFormat.Png); }
        return "saved " + file + " (" + (right - left) + "x" + bottom + ")"; }
    } finally { if (old != IntPtr.Zero) SetThreadDpiAwarenessContext(old); }
  }
}
"@
$WM_CLOSE = 0x10; $WM_COMMAND = 0x111; $cmLayoutConfig = 1010
$Exe = (Resolve-Path -LiteralPath $Exe).ProviderPath
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path -LiteralPath $Out).ProviderPath
# Large top screen with the small bottom screen in the bottom right corner, thin frame on.
$settings = "layout=2`nsmallCorner=7`nsmallBorder=1`n"

function New-App {
  $app = Join-Path $env:TEMP ("pdm-shots-" + [Guid]::NewGuid().ToString("N").Substring(0, 6))
  New-Item -ItemType Directory -Force "$app\userdata" | Out-Null
  Copy-Item -LiteralPath $Exe "$app\ProjectDarkMoon.exe"
  $settings | Set-Content -Encoding ascii "$app\userdata\settings.ini"
  $app
}
function Remove-App([string]$app) {
  if (-not $app -or -not (Test-Path -LiteralPath $app)) { return }
  # The link to -Game goes first, on its own (rmdir removes only the link, never what it points to).
  $link = Get-Item -LiteralPath "$app\userdata\game" -Force -ErrorAction SilentlyContinue
  if ($link -and ($link.Attributes -band [IO.FileAttributes]::ReparsePoint)) { cmd /c rmdir "$($link.FullName)" }
  if (@(Get-ChildItem -LiteralPath $app -Recurse -Force -Attributes ReparsePoint -ErrorAction SilentlyContinue).Count) { "links in $app, not deleted"; return }
  Remove-Item -LiteralPath $app -Recurse -Force
}
# Starts the program on a desktop of its own; returns its process (and the desktop in $desk).
function Start-Hidden([string]$exe, [string]$arguments, [ref]$desk) {
  $name = "pdmshot" + [Guid]::NewGuid().ToString("N").Substring(0, 6)
  $desk.Value = [W]::CreateDesktopW($name, [IntPtr]::Zero, [IntPtr]::Zero, 0, 0x10000000, [IntPtr]::Zero)
  if ($desk.Value -eq [IntPtr]::Zero) { throw "no desktop" }
  $si = New-Object W+SI; $si.cb = [Runtime.InteropServices.Marshal]::SizeOf($si); $si.desktop = $name
  $pi = New-Object W+PI
  if (-not [W]::CreateProcessW($exe, "`"$exe`" $arguments", [IntPtr]::Zero, [IntPtr]::Zero, $false, 0, [IntPtr]::Zero, (Split-Path $exe), [ref]$si, [ref]$pi)) {
    [void][W]::CloseDesktop($desk.Value); $desk.Value = [IntPtr]::Zero
    throw "$exe could not be started"
  }
  $pi
}
function Wait-Window([IntPtr]$desk, [int]$procId, [string]$cls, [string]$title, [int]$seconds) {
  for ($i = 0; $i -lt $seconds * 10; $i++) { $h = [W]::Find($desk, $procId, $cls, $title); if ($h -ne [IntPtr]::Zero) { return $h }; Start-Sleep -Milliseconds 100 }
  throw "window $cls '$title' did not appear"
}
# Closes the program through its main window, as a player would (that also cancels a build); killed only when that
# does not end it within 20 seconds.
function Stop-Hidden($pi, [IntPtr]$desk) {
  if ($pi) {
    $main = [W]::Find($desk, $pi.pid, 'ProjectDarkMoonMain', '')
    if ($main -ne [IntPtr]::Zero) { [void][W]::PostMessageW($main, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero) }
    if ([W]::WaitForSingleObject($pi.process, 20000) -ne 0) { [void][W]::TerminateProcess($pi.process, 9); [void][W]::WaitForSingleObject($pi.process, 5000); "  (had to be ended)" }
    [void][W]::CloseHandle($pi.process); [void][W]::CloseHandle($pi.thread)
  }
  if ($desk -ne [IntPtr]::Zero) { [void][W]::CloseDesktop($desk) }
}
# What the program's log says went wrong, before its folder goes.
function Show-Failure([string]$app) {
  $log = "$app\userdata\projectdarkmoon.log"
  if (Test-Path -LiteralPath $log) { Get-Content -LiteralPath $log | Where-Object { $_ -match 'failed|missing|cannot|could not' } | ForEach-Object { "  log: $_" } }
}

# 1) Config > Screen Layout, opened from the main window of a program without a game.
$app = $null; $pi = $null; $desk = [IntPtr]::Zero
try {
  $app = New-App
  $pi = Start-Hidden "$app\ProjectDarkMoon.exe" "--mute --layout 2 --size 1200 720" ([ref]$desk)
  $main = Wait-Window $desk $pi.pid 'ProjectDarkMoonMain' '' 15
  Start-Sleep -Seconds 2
  [void][W]::PostMessageW($main, $WM_COMMAND, [IntPtr]$cmLayoutConfig, [IntPtr]::Zero)
  $tool = Wait-Window $desk $pi.pid '' 'Screen Layout Config' 15
  Start-Sleep -Seconds 2
  [W]::Shot($tool, "$Out\screen-layout-config.png")
  [void][W]::PostMessageW($tool, $WM_CLOSE, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 800
} finally {
  Stop-Hidden $pi $desk
  Remove-App $app
}

# 2) Preparing the Game while the game's code is compiled (closed before the game starts).
if ($Rom -and $Game) { throw "-Rom or -Game, not both." }
if ($Rom -or $Game) {
  if ($Rom) { $Rom = (Resolve-Path -LiteralPath $Rom).ProviderPath }
  if ($Game) {
    $Game = (Resolve-Path -LiteralPath $Game).ProviderPath
    if (-not (Test-Path -LiteralPath "$Game\code.bin")) { throw "$Game is not the folder of an imported game (no code.bin in it)." }
  }
  # The compiler: a folder with bin\clang++.exe in it, or one level deeper (as Windows' Extract All unpacks the zip).
  $candidates = if ($Toolchain) { @((Resolve-Path -LiteralPath $Toolchain).ProviderPath) } else {
    @(Get-ChildItem -LiteralPath "$PSScriptRoot\..\_toolchain" -Directory -Filter 'llvm-mingw-*' -ErrorAction SilentlyContinue | Sort-Object Name -Descending | ForEach-Object FullName)
  }
  $compiler = $null
  foreach ($c in $candidates) {
    foreach ($d in @($c, (Join-Path $c (Split-Path $c -Leaf)))) { if (-not $compiler -and (Test-Path -LiteralPath "$d\bin\clang++.exe")) { $compiler = $d } }
  }
  if (-not $compiler) { throw "No compiler (bin\clang++.exe) in $(if ($Toolchain) { $Toolchain } else { "$PSScriptRoot\..\_toolchain\llvm-mingw-*" })." }
  $app = $null; $pi = $null; $desk = [IntPtr]::Zero
  $oldToolchain = $env:GM_TOOLCHAIN
  try {
    $app = New-App
    if ($Game) {
      New-Item -ItemType Junction -Path "$app\userdata\game" -Target $Game | Out-Null
    } else {
      # The copy imports the game itself (into its own userdata\game), without a window.
      $pi = Start-Hidden "$app\ProjectDarkMoon.exe" "--import-to `"$app\userdata\game`" `"$Rom`"" ([ref]$desk)
      [void][W]::WaitForSingleObject($pi.process, 600000)
      $code = [uint32]0; [void][W]::GetExitCodeProcess($pi.process, [ref]$code)
      Stop-Hidden $pi $desk; $pi = $null; $desk = [IntPtr]::Zero
      if ($code -ne 0) { Show-Failure $app; throw "The import of $Rom failed (exit code $code)." }
    }
    # The copy has no compiler beside it; the builder's last place to look is GM_TOOLCHAIN (inherited).
    $env:GM_TOOLCHAIN = $compiler
    $pi = Start-Hidden "$app\ProjectDarkMoon.exe" "--mute --run --layout 2 --size 1200 720 --screenshot `"$app\never.png`" --wait 600" ([ref]$desk)
    # Translating takes a few seconds, then the window counts the compiled files ("Compiling the Rom (n of m)").
    # Taken once it has been up for 35 seconds.
    $since = $null; $build = [IntPtr]::Zero; $ready = $false
    for ($i = 0; $i -lt 240 -and -not $ready; $i++) {
      $build = [W]::Find($desk, $pi.pid, '', 'Preparing the Game')
      if ($build -ne [IntPtr]::Zero) { if (-not $since) { $since = Get-Date } elseif (((Get-Date) - $since).TotalSeconds -ge 35) { $ready = $true } }
      else { $since = $null }
      if ([W]::WaitForSingleObject($pi.process, 0) -eq 0) { "  the program ended"; Show-Failure $app; break }
      if (-not $ready) { Start-Sleep -Milliseconds 500 }
    }
    if ($ready) {
      [W]::Shot($build, "$Out\preparing-the-game.png")
    } else { "  Preparing the Game was not up for 35 seconds: preparing-the-game.png not taken" }
  } finally {
    Stop-Hidden $pi $desk
    if ($null -eq $oldToolchain) { Remove-Item Env:GM_TOOLCHAIN -ErrorAction SilentlyContinue } else { $env:GM_TOOLCHAIN = $oldToolchain }
    Remove-App $app
  }
}
