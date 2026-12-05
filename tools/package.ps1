param([string]$Check)
# Makes the release archive _release\ProjectDarkMoon-<version>-windows-x64.zip, <version> being the one the About window
# shows (src\shell\tools.cpp). In it, in a folder named ProjectDarkMoon-<version>-windows-x64:
# - ProjectDarkMoon.exe, built from scratch in build\ and stripped
# - toolchain\: the part of the llvm-mingw toolchain in _toolchain\ that the program needs to build the game module on
#   the player's PC (src\core\build), with the toolchain's licences and the GPL that GCC's include\stdarg.h in it needs
# - README.md with the pictures it shows (docs\screenshots\*.png), LICENSE, docs\STATUS.md
# - THIRD-PARTY-NOTICES.txt beside ProjectDarkMoon.exe: the licences of the toolchain's runtime libraries that are linked
#   into it (the mingw-w64 runtime, libc++, libc++abi, libunwind, compiler-rt) and, in part 3, SoundTouch's notice and
#   the LGPL-2.1 for src\shell\stretch.h
# The toolchain part is found by building a stand-in for a game module (the builder's kit, flags and commands, but no
# game code) with the whole toolchain and taking every file the compiler and the linker read. The stand-in is then built
# again with only that part and an empty PATH, and must come out the same, byte for byte.
# Nothing made from the game may ever be in the archive: the script stops without one if it finds a cartridge image,
# save, key, game file, generated code, game module, anything from userdata or a private file (.claude, *.jsonl, .env).
# The only pictures it may hold are copies of the project's docs\screenshots, the pictures the README shows.
#   powershell -ExecutionPolicy Bypass -File tools\package.ps1
#   powershell -ExecutionPolicy Bypass -File tools\package.ps1 -Check <folder or zip>   (only these checks)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = "$root\build"
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem

function MB([double]$bytes) { [string]::Format([Globalization.CultureInfo]::InvariantCulture, '{0:0.0} MB', $bytes / 1MB) }

# Quotes arguments for a Windows command line.
function Join-Arguments([string[]]$list) {
    ($list | ForEach-Object {
        if ($_ -and $_ -notmatch '[\s"]') { $_ } else { '"' + (($_ -replace '(\\*)"', '$1$1\"') -replace '(\\+)$', '$1$1') + '"' }
    }) -join ' '
}

# Runs a program and returns its exit code and its output (both streams). $environment changes the program's
# environment only; a $null value removes the variable.
function Invoke-Tool([string]$exe, [string[]]$arguments, [string]$dir, [hashtable]$environment = @{}) {
    $si = New-Object Diagnostics.ProcessStartInfo $exe, (Join-Arguments $arguments)
    $si.UseShellExecute = $false
    $si.CreateNoWindow = $true
    $si.RedirectStandardOutput = $true
    $si.RedirectStandardError = $true
    $si.WorkingDirectory = $dir
    foreach ($k in $environment.Keys) {
        if ($null -eq $environment[$k]) { $si.EnvironmentVariables.Remove($k) } else { $si.EnvironmentVariables[$k] = $environment[$k] }
    }
    $p = [Diagnostics.Process]::Start($si)
    $out = $p.StandardOutput.ReadToEndAsync()
    $err = $p.StandardError.ReadToEndAsync()
    $p.WaitForExit()
    [pscustomobject]@{ Code = $p.ExitCode; Output = $out.Result + $err.Result }
}

# Runs a program with its output shown as it comes; stops the script if it fails.
function Invoke-Native([string]$what, [string]$exe, [string[]]$arguments) {
    if (-not (Test-Path -LiteralPath $exe)) { throw "$what`: $exe is missing." }
    $eap = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'  # (what the tools print on stderr is no error of this script)
    try { & $exe @arguments 2>&1 | ForEach-Object { "$_" } | Out-Host } finally { $ErrorActionPreference = $eap }
    if ($LASTEXITCODE) { throw "$what failed (exit code $LASTEXITCODE)." }
}

# Deletes a folder this script made. A link inside would make Remove-Item delete what it points to, so then it stops.
function Remove-Folder([string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { return }
    $links = @(@(Get-Item -LiteralPath $path -Force) + @(Get-ChildItem -LiteralPath $path -Recurse -Force) |
        Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint })
    if ($links) { throw "$($links[0].FullName) is a link; delete $path by hand." }
    Remove-Item -LiteralPath $path -Recurse -Force
}

# What may not be released, in an unpacked package: one line per problem.
function Find-Problems([string]$dir) {
    $problems = New-Object Collections.Generic.List[string]
    # Everything the program and the game left in the project, by size, to recognize copies under other names.
    $theirs = @{}
    $left = @(Get-ChildItem -LiteralPath $root -Directory -Force -Filter 'userdata*' | ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -Recurse -File -Force }) +
            @(Get-ChildItem -LiteralPath $root -File -Force | Where-Object { $_.Extension -match '^\.(3ds|cci|cxi|cia|sav)$' })
    foreach ($f in $left) {
        if (-not $f.Length) { continue }
        if ($theirs.ContainsKey($f.Length)) { $theirs[$f.Length] += $f.FullName } else { $theirs[$f.Length] = @($f.FullName) }
    }
    $base = (Get-Item -LiteralPath $dir -Force).FullName.TrimEnd('\')
    foreach ($item in Get-ChildItem -LiteralPath $base -Recurse -Force) {
        $rel = $item.FullName.Substring($base.Length + 1)
        $n = $item.Name
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { $problems.Add("$rel is a link") }
        if ($item.PSIsContainer) {
            if ($n -match '^(userdata.*|recomp|gen|obj|build-[0-9A-F]{16}|game|game\.partial|romfs|exefs|save|shadercache|\.claude|\.git)$') {
                $problems.Add("$rel\ is a folder of the program's data, the game or the builder")
            }
            continue
        }
        # The pictures README.md shows may be there as copies of the project's docs\screenshots; any other picture could
        # show the game (F12 saves the game's screens as PNG files).
        $picture = $rel -match '^docs\\screenshots\\[^\\]+\.png$'
        if ($picture) {
            $mine = "$root\docs\screenshots\$n"
            if (-not (Test-Path -LiteralPath $mine -PathType Leaf) -or
                (Get-FileHash -LiteralPath $mine -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $item.FullName -Algorithm SHA256).Hash) {
                $problems.Add("$rel is not the picture of that name in the project's docs\screenshots")
            }
        }
        if (($n -match '\.(3ds|cci|cxi|cia|app|sav|bin|key|jsonl|log|ini|png|wav|cso|stamp|lock|tmp)$' -and -not $picture) -or
            $n -match '^(boot9|aes_keys|seeddb|\.env)' -or $n -match '0x2c' -or $n -match '^(game[-_]|entries-|functions\.|marks\.)') {
            $problems.Add("$rel is a game, key, save, data or private file, or made by the recompiler")
        }
        if ($n -match '\.(dll|exe)$' -and $rel -ne 'ProjectDarkMoon.exe') {
            $text = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($item.FullName))
            if ($text.Contains('gm_module_info') -or $text.Contains('gm_module_bind')) { $problems.Add("$rel is a game module") }
        }
        if ($rel -eq 'ProjectDarkMoon.exe' -and $item.Length -gt 16MB) {
            $problems.Add("ProjectDarkMoon.exe has $(MB $item.Length): it holds the game's code (without it, it has about 2 MB)")
        }
        if ($theirs.ContainsKey($item.Length)) {
            $hash = (Get-FileHash -LiteralPath $item.FullName -Algorithm SHA256).Hash
            foreach ($other in $theirs[$item.Length]) {
                if ((Get-FileHash -LiteralPath $other -Algorithm SHA256).Hash -eq $hash) { $problems.Add("$rel is a copy of $other"); break }
            }
        }
    }
    $needs = @('ProjectDarkMoon.exe', 'THIRD-PARTY-NOTICES.txt', 'LICENSE', 'docs\STATUS.md')
    # The pictures: all of the project's docs\screenshots, and every one the README.md in the package shows.
    if (Test-Path -LiteralPath "$root\docs\screenshots") {
        $needs += @(Get-ChildItem -LiteralPath "$root\docs\screenshots" -File -Force | Where-Object { $_.Extension -eq '.png' } |
            ForEach-Object { "docs\screenshots\$($_.Name)" })
    }
    if (Test-Path -LiteralPath "$base\README.md") {
        foreach ($m in [regex]::Matches([IO.File]::ReadAllText("$base\README.md"), 'docs/screenshots/[\w.-]+\.\w+')) {
            if ($needs -notcontains $m.Value.Replace('/', '\')) { $needs += $m.Value.Replace('/', '\') }
        }
    }
    $needs += 'toolchain\bin\clang++.exe', 'toolchain\LICENSE.TXT'
    foreach ($need in $needs) {
        if (-not (Test-Path -LiteralPath "$base\$need")) { $problems.Add("$need is missing") }
    }
    $problems
}

# The same for a zip: its names, then what it unpacks to.
function Find-ZipProblems([string]$zipPath) {
    $problems = New-Object Collections.Generic.List[string]
    $top = [IO.Path]::GetFileNameWithoutExtension($zipPath)
    $z = [IO.Compression.ZipFile]::OpenRead($zipPath)
    try {
        foreach ($e in $z.Entries) {
            if ($e.FullName.Contains('\') -or -not $e.FullName.StartsWith("$top/")) { $problems.Add("$($e.FullName) is not in the folder $top/") }
        }
    } finally { $z.Dispose() }
    $dir = "$build\release-check"
    Remove-Folder $dir
    [IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $dir)
    try {
        if (Test-Path -LiteralPath "$dir\$top") { foreach ($p in Find-Problems "$dir\$top") { $problems.Add($p) } }
    } finally { Remove-Folder $dir }
    $problems
}

if ($Check) {
    $Check = (Resolve-Path -LiteralPath $Check).ProviderPath
    $found = if (Test-Path -LiteralPath $Check -PathType Container) { @(Find-Problems $Check) } else { @(Find-ZipProblems $Check) }
    if ($found) {
        $found | ForEach-Object { "  $_" }
        "$Check must not be released."
        exit 1
    }
    "$Check`: nothing found that may not be released."
    exit 0
}

$tools = "$root\_toolchain"
$llvm = Get-ChildItem -LiteralPath $tools -Directory -Filter 'llvm-mingw-*' | Where-Object { Test-Path -LiteralPath "$($_.FullName)\bin\clang++.exe" } |
    Sort-Object Name | Select-Object -Last 1
$cmake = Get-ChildItem -LiteralPath $tools -Directory -Filter 'cmake-*' | Sort-Object Name | Select-Object -Last 1
if (-not $llvm -or -not $cmake) { throw "llvm-mingw and CMake are needed in $tools." }
$llvm = $llvm.FullName
$env:PATH = "$llvm\bin;$($cmake.FullName)\bin;$tools;$env:PATH"

# ProjectDarkMoon.exe links this toolchain's runtime libraries statically, so THIRD-PARTY-NOTICES.txt must name it and
# hold its notices as the toolchain has them (line ends and spaces at line ends aside).
function Get-Text([string]$path) { ([IO.File]::ReadAllText($path) -replace '\r', '') -replace '(?m)[ \t]+$', '' }
$notices = Get-Text "$root\THIRD-PARTY-NOTICES.txt"
foreach ($f in "$llvm\x86_64-w64-mingw32\share\mingw32\COPYING.MinGW-w64-runtime.txt", "$llvm\LICENSE.TXT") {
    if (-not $notices.Contains((Get-Text $f).Trim())) { throw "THIRD-PARTY-NOTICES.txt does not hold $f as it is; copy it in again." }
}
$release = [regex]::Match((Split-Path -Leaf $llvm), '^llvm-mingw-(\d+)').Groups[1].Value
if (-not $release -or -not $notices.Contains("llvm-mingw $release")) { throw "THIRD-PARTY-NOTICES.txt does not name the toolchain in $llvm." }

$about = Select-String -LiteralPath "$root\src\shell\tools.cpp" -Pattern 'L"Project Dark Moon (\d+\.\d+\.\d+)"' | Select-Object -First 1
if (-not $about) { throw 'The About window (src\shell\tools.cpp) shows no version.' }
$version = $about.Matches[0].Groups[1].Value
$name = "ProjectDarkMoon-$version-windows-x64"
# The version (and the toolchain the compiler message names) is written in several places; none may be left behind.
$places = [ordered]@{
    'res\app.rc' = @("#define GM_VERSION $($version.Replace('.', ',')),0", "#define GM_VERSION_TEXT `"$version`"")
    'res\app.manifest' = @("name=`"ProjectDarkMoon`" version=`"$version.0`"")
    'src\core\build\builder.cpp' = @("$name.zip", "llvm-mingw-$release-ucrt-x86_64.zip")
    'README.md' = @("$name.zip", "llvm-mingw $release")
    'docs\STATUS.md' = @("version $version", "llvm-mingw $release")
    'THIRD-PARTY-NOTICES.txt' = @("$name.zip")
}
# ...and no other llvm-mingw release may be named anywhere.
foreach ($file in 'README.md', 'docs\STATUS.md', 'src\core\build\builder.cpp', 'THIRD-PARTY-NOTICES.txt') {
    foreach ($m in [regex]::Matches([IO.File]::ReadAllText("$root\$file"), '(?:llvm-mingw[- ]|releases/tag/)(\d{8})')) {
        if ($m.Groups[1].Value -ne $release) { throw "$file names llvm-mingw $($m.Groups[1].Value), not $release." }
    }
}
foreach ($file in $places.Keys) {
    $text = [IO.File]::ReadAllText("$root\$file")
    foreach ($want in $places[$file]) { if (-not $text.Contains($want)) { throw "$file does not say '$want' (version $version, llvm-mingw $release)." } }
}
# Nor may a placeholder for a number still to be measured be left in the texts that go into the zips.
foreach ($file in 'README.md', 'docs\STATUS.md', 'THIRD-PARTY-NOTICES.txt') {
    $left = [regex]::Match([IO.File]::ReadAllText("$root\$file"), '<<[A-Za-z0-9_-]+>>|<version>')
    if ($left.Success) { throw "$file still holds the placeholder $($left.Value)." }
}
$out = "$root\_release\$name"
$zip = "$out.zip"

# From scratch, so no setting or file of an earlier build (one that linked the game's code, say) can come along.
"Building in $build"
$cmakeExe = "$($cmake.FullName)\bin\cmake.exe"
Invoke-Native 'Configuring' $cmakeExe @('--fresh', '-S', $root, '-B', $build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_C_COMPILER=clang',
    '-DCMAKE_CXX_COMPILER=clang++', '-DCMAKE_RC_COMPILER=llvm-windres', '-DCMAKE_CXX_SCAN_FOR_MODULES=OFF')
Invoke-Native 'Building' $cmakeExe @('--build', $build)

Remove-Folder $out
if (Test-Path -LiteralPath $zip) { Remove-Item -LiteralPath $zip -Force }
New-Item -ItemType Directory -Force "$out\docs\screenshots" | Out-Null
Copy-Item -LiteralPath "$build\ProjectDarkMoon.exe" "$out\ProjectDarkMoon.exe"
Invoke-Native 'Stripping ProjectDarkMoon.exe' "$llvm\bin\llvm-strip.exe" @("$out\ProjectDarkMoon.exe")
if (Test-Path -LiteralPath "$root\README.md") { Copy-Item -LiteralPath "$root\README.md" "$out\README.md" }
Copy-Item -LiteralPath "$root\LICENSE" "$out\LICENSE"
Copy-Item -LiteralPath "$root\THIRD-PARTY-NOTICES.txt" "$out\THIRD-PARTY-NOTICES.txt"
Copy-Item -LiteralPath "$root\docs\STATUS.md" "$out\docs\STATUS.md"
Get-ChildItem -LiteralPath "$root\docs\screenshots" -File -Force | Where-Object { $_.Extension -eq '.png' } |
    ForEach-Object { Copy-Item -LiteralPath $_.FullName "$out\docs\screenshots\$($_.Name)" }

# The stand-in, in folders laid out like the builder's: the kit as the program carries it (build\kit_files.cpp names its
# files and flags), one file like the generated code and the function table.
$kit = [IO.File]::ReadAllText("$build\kit_files.cpp")
$kitFiles = @([regex]::Matches($kit, '\{"([^"]+)", k\d+, \d+\}') | ForEach-Object { $_.Groups[1].Value })
$flags = @(([regex]::Match($kit, 'kFlags\[\] = "((?:[^"\\]|\\.)*)"').Groups[1].Value -replace '\\(.)', '$1') -split '\s+' | Where-Object { $_ })
if (-not $kitFiles -or -not $flags) { throw "$build\kit_files.cpp names no kit." }
$check = "$build\toolchain-check"
Remove-Folder $check

function New-StandIn([string]$dir) {
    foreach ($f in $kitFiles) {
        New-Item -ItemType Directory -Force (Split-Path "$dir\kit\$f") | Out-Null
        Copy-Item -LiteralPath "$root\src\$f" "$dir\kit\$f"
    }
    New-Item -ItemType Directory -Force "$dir\gen", "$dir\obj" | Out-Null
    [IO.File]::WriteAllText("$dir\gen\code.cpp", @'
#include "core/arm/rt.h"
#include "core/patches.h"

void f_00100000(arm::Cpu& c) { c.r[0] = u32(std::sqrt(double(c.r[1]))); }
'@)
    [IO.File]::WriteAllText("$dir\gen\table.cpp", @'
#include "core/arm/module.h"

void f_00100000(arm::Cpu& c);

extern const arm::FnEntry gm_table[] = {
    {0x00100000u, f_00100000},
};
extern const size_t gm_tableCount = sizeof gm_table / sizeof *gm_table;
extern const u64 gm_madeFrom = 0x0ull;
'@)
}

# Compiles the stand-in in $dir with the toolchain $tc as the builder compiles a module, then links it into module.dll
# (without a time stamp, so two links can be compared). With -Trace the compiler and the linker also tell what they read.
function Build-StandIn([string]$dir, [string]$tc, [switch]$Trace) {
    # An empty PATH, and none of the variables that would point the compiler elsewhere.
    $bare = @{ PATH = ''; CPATH = $null; C_INCLUDE_PATH = $null; CPLUS_INCLUDE_PATH = $null; LIBRARY_PATH = $null; COMPILER_PATH = $null; CCC_OVERRIDE_OPTIONS = $null }
    $text = ''
    $objects = @()
    foreach ($src in 'gen/code.cpp', 'gen/table.cpp', 'kit/core/arm/module.cpp') {
        $obj = 'obj/' + [IO.Path]::GetFileNameWithoutExtension($src) + '.o'
        $a = @('-MD', '-MF', "$obj.d") + $flags + @('-DGM_KIT_HASH=0x00000000u', '-Ikit', '-c', $src, '-o', $obj)
        if ($Trace) { $a = @('-v') + $a }
        $r = Invoke-Tool "$tc\bin\clang++.exe" $a $dir $bare
        if ($r.Code) { throw "The compiler in $tc could not compile $src (exit code $($r.Code)):`n$($r.Output)" }
        $text += $r.Output
        $objects += $obj
    }
    $a = @('-shared', '-static', '-Wl,--no-insert-timestamp', '-o', 'module.dll') + $objects
    if ($Trace) { $a = @('-v', '-Wl,--verbose') + $a }
    $r = Invoke-Tool "$tc\bin\clang++.exe" $a $dir $bare
    if ($r.Code) { throw "The compiler in $tc could not link the stand-in (exit code $($r.Code)):`n$($r.Output)" }
    $text + $r.Output
}

"Finding the part of $llvm that builds a game module"
New-StandIn "$check\whole"
$log = Build-StandIn "$check\whole" $llvm -Trace
$used = New-Object 'Collections.Generic.SortedSet[string]' ([StringComparer]::OrdinalIgnoreCase)
$tcRoot = $llvm.TrimEnd('\') + '\'
function Add-Used([string]$path) {
    try { $full = [IO.Path]::GetFullPath([IO.Path]::Combine("$check\whole", $path.Replace('/', '\'))) } catch { return $false }
    if (-not $full.StartsWith($tcRoot, [StringComparison]::OrdinalIgnoreCase) -or -not [IO.File]::Exists($full)) { return $false }
    $used.Add($full.Substring($tcRoot.Length))
}
# The programs: clang++.exe (what the builder starts), the compiler it runs and the linker; then the DLLs they load.
[void](Add-Used "$llvm\bin\clang++.exe")
foreach ($m in [regex]::Matches($log, '(?m)^\s*"([^"]+)"\s')) {
    if (-not (Add-Used $m.Groups[1].Value)) { [void](Add-Used "$($m.Groups[1].Value).exe") }
}
do {
    $more = $false
    foreach ($program in @($used | Where-Object { $_ -match '\.(exe|dll)$' })) {
        $r = Invoke-Tool "$llvm\bin\llvm-readobj.exe" @('--coff-imports', "$llvm\$program") $root
        foreach ($m in [regex]::Matches($r.Output, 'Name: (\S+)')) { if (Add-Used "$llvm\bin\$($m.Groups[1].Value)") { $more = $true } }
    }
} while ($more)
# Their settings: the configuration files the compiler reads, and the ones those name.
foreach ($m in [regex]::Matches($log, '(?m)^Configuration file: (.+?)\s*$')) {
    $cfg = [IO.Path]::GetFullPath($m.Groups[1].Value.Replace('/', '\'))
    [void](Add-Used $cfg)
    foreach ($line in [IO.File]::ReadAllLines($cfg)) { if ($line -match '^@(.+)$') { [void](Add-Used (Join-Path (Split-Path $cfg) $Matches[1].Trim())) } }
}
# The headers (from the compiler's dependency files) and what the linker read: start-up objects and libraries.
foreach ($d in Get-ChildItem -LiteralPath "$check\whole\obj" -Filter '*.d') {
    $text = [IO.File]::ReadAllText($d.FullName) -replace '\\\r?\n', ' '
    $text = $text.Substring($text.IndexOf(': ') + 2)
    # (Spaces and # are escaped with a backslash, $ is doubled; other backslashes are Windows' own.)
    foreach ($m in [regex]::Matches($text, '(?:\\ |\S)+')) { [void](Add-Used ($m.Value -replace '\\([ #])', '$1' -replace '\$\$', '$')) }
}
foreach ($m in [regex]::Matches($log, '(?m)^ld\.lld: Reading (.+?)\s*$')) { [void](Add-Used $m.Groups[1].Value) }

# The licences: LLVM's (Clang, LLD, libc++, libunwind, compiler-rt), mingw-w64's, and that of llvm-mingw's own clang++.exe,
# which the toolchain carries only at the top of its wrapper scripts.
[void](Add-Used "$llvm\LICENSE.TXT")
Get-ChildItem -LiteralPath "$llvm\x86_64-w64-mingw32\share\mingw32" -File | ForEach-Object { [void](Add-Used $_.FullName) }
$notice = @()
foreach ($line in [IO.File]::ReadAllLines("$llvm\bin\clang-target-wrapper.sh") | Select-Object -Skip 1) {
    if ($line -notmatch '^#') { break }
    $notice += $line -replace '^# ?', ''
}
$notice = ($notice -join "`r`n").Trim()
if ($notice -notmatch 'Copyright' -or $notice -notmatch 'Permission') { throw "The licence of llvm-mingw's wrappers is not at the top of $llvm\bin\clang-target-wrapper.sh." }

foreach ($rel in $used) {
    New-Item -ItemType Directory -Force (Split-Path "$out\toolchain\$rel") | Out-Null
    Copy-Item -LiteralPath "$llvm\$rel" "$out\toolchain\$rel"
}
[IO.File]::WriteAllText("$out\toolchain\LICENSE.llvm-mingw-wrapper.txt",
    "bin\clang++.exe is llvm-mingw's clang-target-wrapper (https://github.com/mstorsjo/llvm-mingw), under this licence:`r`n`r`n$notice`r`n")
# include\stdarg.h is GCC's, under the GPL (version 2 or later), and mingw-w64's COPYING.MinGW-w64.txt sends GCC's parts
# to "the file COPYING.GPLv3": the GPL goes there, from the copy llvm-mingw carries as share\gendef\COPYING.txt.
$gpl = "$llvm\share\gendef\COPYING.txt"
if (-not (Test-Path -LiteralPath $gpl) -or -not ([IO.File]::ReadAllText($gpl)).Contains('GNU GENERAL PUBLIC LICENSE') -or
    -not ([IO.File]::ReadAllText($gpl)).Contains('Version 3, 29 June 2007')) { throw "$gpl is not the GNU GPL, version 3." }
Copy-Item -LiteralPath $gpl "$out\toolchain\x86_64-w64-mingw32\share\mingw32\COPYING.GPLv3"

"Building the stand-in again with only that part and an empty PATH"
New-StandIn "$check\part"
[void](Build-StandIn "$check\part" "$out\toolchain")
foreach ($f in 'obj\code.o', 'obj\table.o', 'obj\module.o', 'module.dll') {
    $a = [IO.File]::ReadAllBytes("$check\whole\$f")
    $b = [IO.File]::ReadAllBytes("$check\part\$f")
    if ($f.EndsWith('.o')) { foreach ($i in 4..7) { $a[$i] = 0; $b[$i] = 0 } }  # (when the object was made)
    $sha = [Security.Cryptography.SHA256]::Create()
    if ([BitConverter]::ToString($sha.ComputeHash($a)) -ne [BitConverter]::ToString($sha.ComputeHash($b))) {
        throw "With only the toolchain part, $f comes out different from the whole toolchain's."
    }
}
Remove-Folder $check

"Checking $out"
$problems = @(Find-Problems $out)
if ($problems) {
    $problems | ForEach-Object { "  $_" }
    Remove-Folder $out
    throw 'Nothing was packaged: the release folder held what may not be released.'
}
# Writes the release folder into a zip (one top folder, forward slashes, sorted) and checks it.
function Write-Zip([string]$path) {
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
    $z = [IO.Compression.ZipFile]::Open($path, 'Create')
    try {
        [void]$z.CreateEntry("$name/")
        foreach ($item in Get-ChildItem -LiteralPath $out -Recurse -Force | Sort-Object FullName) {
            $rel = $item.FullName.Substring($out.Length + 1)
            $entry = "$name/" + $rel.Replace('\', '/')
            if ($item.PSIsContainer) { [void]$z.CreateEntry("$entry/") }
            else { [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, $item.FullName, $entry, [IO.Compression.CompressionLevel]::Optimal) }
        }
    } finally { $z.Dispose() }
    "Checking $path"
    $problems = @(Find-ZipProblems $path)
    if ($problems) {
        $problems | ForEach-Object { "  $_" }
        Remove-Item -LiteralPath $path -Force
        throw 'The archive held what may not be released; it was deleted.'
    }
}
Write-Zip $zip

$files = @(Get-ChildItem -LiteralPath $out -Recurse -File -Force)
$part = @(Get-ChildItem -LiteralPath "$out\toolchain" -Recurse -File -Force)
$headers = @($part | Where-Object { $_.Extension -notmatch '^\.(exe|dll|cfg|a|o)$' -and $_.Name -notmatch '^(LICENSE|COPYING)' })
"toolchain\ ($($part.Count) files, $(MB ($part | Measure-Object Length -Sum).Sum)):"
"  programs and DLLs: " + (($part | Where-Object { $_.Extension -match '^\.(exe|dll)$' } | ForEach-Object Name) -join ', ')
"  settings: " + (($part | Where-Object { $_.Extension -eq '.cfg' } | ForEach-Object Name) -join ', ')
"  start-up objects and libraries: " + (($part | Where-Object { $_.Extension -match '^\.(a|o)$' } | ForEach-Object Name) -join ', ')
"  headers: $($headers.Count) files, $(MB ($headers | Measure-Object Length -Sum).Sum)"
"  licences: " + (($part | Where-Object { $_.Name -match '^(LICENSE|COPYING)' } | ForEach-Object Name) -join ', ')
"Made $zip"
"  $(MB (Get-Item -LiteralPath $zip).Length); unpacked $(MB ($files | Measure-Object Length -Sum).Sum) in $($files.Count) files"
