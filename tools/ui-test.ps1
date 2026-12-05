param([string]$Exe, [string]$Data, [switch]$Mute, [switch]$Sound)
# Starts the program on its own invisible desktop, checks title and menu, opens config windows through the
# menu and closes them with their Cancel/Close/OK buttons and with Esc. Nothing appears on the user's screen.
#   powershell -ExecutionPolicy Bypass -File tools\ui-test.ps1 -Exe <ProjectDarkMoon.exe> [-Data <folder>] [-Mute | -Sound]
# The program runs the game imported next to it (userdata\game). Without one it would import a cartridge image lying
# next to it or ask for one in a file dialog that nobody can answer on that desktop, so the script stops at once then.
# -Data passes --data: the saves, the shader cache and the screenshots of the run go into that folder (the log and the
# compiled game code stay in userdata), and the program's own userdata\save stays as it is (checked after the run). The program runs muted (--mute), as the script always started it: -Mute asks
# for that, -Sound leaves --mute out (powershell -File cannot pass -Mute:$false). --mute or --data makes it a test run,
# which does not write settings.ini and leaves the Windows key settings alone; -Sound without -Data is a normal run.
if (-not $Exe -or -not (Test-Path -LiteralPath $Exe -PathType Leaf)) { "no program at '$Exe' (-Exe <path of ProjectDarkMoon.exe>)"; exit 1 }
$Exe = (Resolve-Path -LiteralPath $Exe).ProviderPath
$dir = Split-Path $Exe
$missing = @('game.ini', 'code.bin', 'romfs.bin' | Where-Object { -not (Test-Path -LiteralPath "$dir\userdata\game\$_" -PathType Leaf) })
if ($missing) { "no game imported next to the program ($dir\userdata\game has no $($missing -join ', ')): import it with the program first"; exit 1 }
# Without a compiled game module the program would first open Preparing the Game, a tool window like the ones tested
# (checked again once it runs: the module must also fit this version of the game and this build of the program).
if (-not (Get-ChildItem -LiteralPath "$dir\userdata\recomp" -Filter 'game-*.dll' -ErrorAction SilentlyContinue)) { "no compiled game module in $dir\userdata\recomp: start the program once and let Preparing the Game finish"; exit 1 }
$commandLine = "`"$Exe`""
if ($Mute -and $Sound) { "-Mute and -Sound exclude each other"; exit 1 }
if (-not $Sound) { $commandLine += " --mute" }
$saves = "$dir\userdata\save"
if ($Data) {
  # A full path, as the program's current folder is its own; trailing backslashes doubled, or they would escape the quote.
  $Data = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Data))
  $d = $Data.TrimEnd('\')
  if ($d -eq "$dir\userdata" -or $d -eq $saves -or $d.StartsWith("$saves\", [StringComparison]::OrdinalIgnoreCase)) { "-Data must be a folder other than $dir\userdata and its save folder"; exit 1 }
  [void][IO.Directory]::CreateDirectory($Data)
  $commandLine += " --data `"$($Data -replace '(\\+)$', '$1$1')`""
}
# The program's own saves as they are before the run, to tell afterwards that a run with -Data left them alone.
function Get-Saves {
  if (Test-Path -LiteralPath $saves) {
    (@(Get-Item -LiteralPath $saves -Force) + @(Get-ChildItem -LiteralPath $saves -Recurse -Force) | ForEach-Object { "$($_.FullName) $($_.Length) $($_.LastWriteTimeUtc.Ticks)" }) -join "`n"
  }
}
$savesBefore = Get-Saves
Add-Type -TypeDefinition @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class U {
  [DllImport("user32.dll", SetLastError=true)] public static extern IntPtr CreateDesktopW([MarshalAs(UnmanagedType.LPWStr)] string n, IntPtr a, IntPtr b, uint f, uint acc, IntPtr sa);
  [DllImport("user32.dll")] public static extern bool CloseDesktop(IntPtr d);
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumDesktopWindows(IntPtr d, EnumProc f, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr h, EnumProc f, IntPtr l);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetMenu(IntPtr h);
  [DllImport("user32.dll")] public static extern int GetMenuItemCount(IntPtr m);
  [DllImport("user32.dll")] public static extern IntPtr GetSubMenu(IntPtr m, int i);
  [DllImport("user32.dll")] public static extern uint GetMenuItemID(IntPtr m, int i);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetMenuStringW(IntPtr m, uint id, StringBuilder s, int n, uint f);
  [DllImport("user32.dll")] public static extern IntPtr PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [DllImport("user32.dll")] public static extern IntPtr SendMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
  [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)] public struct SI { public int cb; public string r; public string desk; public string title; public int x,y,w,h,cx,cy,fill,flags; public short show, r2; public IntPtr r3, i, o, e; }
  [StructLayout(LayoutKind.Sequential)] public struct PI { public IntPtr p, t; public int pid, tid; }
  [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)] public static extern bool CreateProcessW(string app, string cmd, IntPtr pa, IntPtr ta, bool inh, uint flags, IntPtr env, string dir, ref SI si, out PI pi);
  [DllImport("kernel32.dll")] public static extern uint WaitForSingleObject(IntPtr h, uint ms);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out int pid);
  public static List<IntPtr> Top(IntPtr desk, int pid) {
    var l = new List<IntPtr>();
    EnumDesktopWindows(desk, (h, x) => { int p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h)) l.Add(h); return true; }, IntPtr.Zero);
    return l;
  }
  public static List<IntPtr> Children(IntPtr w) { var l = new List<IntPtr>(); EnumChildWindows(w, (h, x) => { l.Add(h); return true; }, IntPtr.Zero); return l; }
  public static string Text(IntPtr h) { var s = new StringBuilder(512); GetWindowTextW(h, s, 512); return s.ToString(); }
  public static string Cls(IntPtr h) { var s = new StringBuilder(128); GetClassNameW(h, s, 128); return s.ToString(); }
}
"@
$deskName = "gmtest" + [Environment]::TickCount
$desk = [U]::CreateDesktopW($deskName, [IntPtr]::Zero, [IntPtr]::Zero, 0, 0x10000000, [IntPtr]::Zero)
$si = New-Object U+SI; $si.cb = [Runtime.InteropServices.Marshal]::SizeOf($si); $si.desk = $deskName
$pi = New-Object U+PI
if (-not [U]::CreateProcessW($Exe, $commandLine, [IntPtr]::Zero, [IntPtr]::Zero, $false, 0, [IntPtr]::Zero, $dir, [ref]$si, [ref]$pi)) { "start failed"; exit 1 }
$procId = $pi.pid
$main = [IntPtr]::Zero
try {
  for ($i = 0; $i -lt 50 -and $main -eq [IntPtr]::Zero; $i++) { Start-Sleep -Milliseconds 200; foreach ($w in [U]::Top($desk, $procId)) { if ([U]::Cls($w) -eq "ProjectDarkMoonMain") { $main = $w } } }
  if ($main -eq [IntPtr]::Zero) { "main window not found"; exit 1 }
  for ($i = 0; $i -lt 10; $i++) {
    Start-Sleep -Milliseconds 200
    foreach ($w in [U]::Top($desk, $procId)) {
      if ([U]::Text($w) -eq "Preparing the Game") { "the game module is not up to date (Preparing the Game opened): start the program once and let it finish"; exit 1 }
    }
  }
  "title: " + [U]::Text($main)
  $menu = [U]::GetMenu($main)
  $ids = @{}
  for ($i = 0; $i -lt [U]::GetMenuItemCount($menu); $i++) {
    $sb = New-Object Text.StringBuilder 256; [void][U]::GetMenuStringW($menu, $i, $sb, 256, 0x400)
    $sub = [U]::GetSubMenu($menu, $i); $items = @()
    for ($j = 0; $j -lt [U]::GetMenuItemCount($sub); $j++) {
      $id = [U]::GetMenuItemID($sub, $j); $s2 = New-Object Text.StringBuilder 256; [void][U]::GetMenuStringW($sub, $j, $s2, 256, 0x400)
      if ($s2.Length) { $items += $s2.ToString().Split("`t")[0]; $ids[$s2.ToString().Split("`t")[0]] = $id }
    }
    "menu " + $sb.ToString() + ": " + ($items -join " | ")
  }
  # The tool window the command opens: one that was not there before.
  function Open-Tool($name) {
    $before = @([U]::Top($desk, $procId))
    [void][U]::PostMessageW($main, 0x111, [IntPtr]$ids[$name], [IntPtr]::Zero)
    for ($k = 0; $k -lt 25; $k++) {
      Start-Sleep -Milliseconds 100
      foreach ($w in [U]::Top($desk, $procId)) { if ([U]::Cls($w) -eq "ProjectDarkMoonTool" -and $before -notcontains $w) { return $w } }
    }
    return [IntPtr]::Zero
  }
  foreach ($case in @(@("&Video...", "Cancel"), @("Screen &Layout...", "Cancel"), @("&Sound...", "Cancel"), @("&Controls...", "Cancel"), @("&Keyboard Layout...", "Close"), @("&About Project Dark Moon...", "OK"), @("&Game Information...", "Close"), @("&Sound...", "ESC"), @("&About Project Dark Moon...", "ENTER"))) {
    $t = Open-Tool $case[0]
    if ($t -eq [IntPtr]::Zero) { "{0}: did not open" -f $case[0]; continue }
    $title = [U]::Text($t)
    if ($case[1] -eq "ESC") { [void][U]::PostMessageW($t, 0x111, [IntPtr]2, [IntPtr]::Zero) }
    elseif ($case[1] -eq "ENTER") { [void][U]::PostMessageW($t, 0x111, [IntPtr]1, [IntPtr]::Zero) }
    else {
      $btn = [U]::Children($t) | Where-Object { [U]::Cls($_) -eq "Button" -and [U]::Text($_) -eq $case[1] } | Select-Object -First 1
      if (-not $btn) { "{0}: no {1} button" -f $title, $case[1]; continue }
      [void][U]::PostMessageW($btn, 0x00F5, [IntPtr]::Zero, [IntPtr]::Zero)  # BM_CLICK
    }
    Start-Sleep -Milliseconds 400
    "{0} -> {1}: {2}" -f $title, $case[1], $(if ([U]::IsWindow($t)) { "STILL OPEN" } else { "closed" })
    if ([U]::IsWindow($t)) { [void][U]::PostMessageW($t, 0x10, [IntPtr]::Zero, [IntPtr]::Zero); Start-Sleep -Milliseconds 300 }
  }
} finally {
  # Closed through its main window first, as the player would close it, so the game and the renderer are shut down
  # cleanly; killed only when that does not end it within 15 seconds.
  if ($main -ne [IntPtr]::Zero) { [void][U]::PostMessageW($main, 0x10, [IntPtr]::Zero, [IntPtr]::Zero) }  # WM_CLOSE
  if ($main -eq [IntPtr]::Zero -or [U]::WaitForSingleObject($pi.p, 15000) -ne 0) {
    Stop-Process -Id $procId -Force -ErrorAction SilentlyContinue
    [void][U]::WaitForSingleObject($pi.p, 5000)
  }
  [void][U]::CloseDesktop($desk)
}
if ($Data) {
  if ((Get-Saves) -ne $savesBefore) { "userdata\save: CHANGED by the run, although its data was to go to $Data"; exit 1 }
  "userdata\save: untouched (the run's saves, if any, are in $Data\save)"
}
