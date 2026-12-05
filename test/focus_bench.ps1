param(
    [int]$Workspace = 9,
    [int]$Settle = 1200
)
$ErrorActionPreference = 'Stop'

$root = Join-Path $env:LOCALAPPDATA 'Riceport'
$hyprctl = Join-Path $root 'root\riceport\bin\hyprctl.exe'
$probe = Join-Path $PSScriptRoot '..\build\riceport-focus-window.exe'
$wm = Join-Path $root 'app\riceport-wm.exe'
if (-not (Test-Path $probe)) { throw "Missing $probe" }

Add-Type @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class FB {
    [StructLayout(LayoutKind.Sequential)] public struct R { public int L, T, Ri, B; }
    [StructLayout(LayoutKind.Sequential)] public struct PT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] struct MI { public int dx, dy; public uint data, flags, time; public IntPtr extra; }
    [StructLayout(LayoutKind.Sequential)] struct IN { public uint type; public MI mi; }
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string c, string t);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out PT p);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern IntPtr WindowFromPoint(PT p);
    [DllImport("user32.dll")] public static extern IntPtr GetAncestor(IntPtr h, uint f);
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] static extern uint SendInput(uint n, IN[] i, int s);
    public static string Title(IntPtr h) { var s = new StringBuilder(128); GetWindowTextW(h, s, 128); return s.ToString(); }
    public static IntPtr Root(int x, int y) { var p = new PT { X = x, Y = y }; return GetAncestor(WindowFromPoint(p), 2); }
    public static int InputSize() { return Marshal.SizeOf(typeof(IN)); }
    static void Send(uint flags, int dx, int dy) { var i = new IN[] { new IN { type = 0, mi = new MI { dx = dx, dy = dy, flags = flags } } }; if (SendInput(1, i, Marshal.SizeOf(typeof(IN))) != 1) throw new InvalidOperationException("SendInput failed"); }
    public static void Nudge() { Send(1, 1, 0); System.Threading.Thread.Sleep(30); Send(1, -1, 0); }
    public static void Click() { Send(2, 0, 0); System.Threading.Thread.Sleep(40); Send(4, 0, 0); }
}
'@

if ([FB]::InputSize() -ne 40) { throw "INPUT size is $([FB]::InputSize()), expected 40" }
function Invoke-Hypr([string[]]$Arguments) { (& $hyprctl @Arguments 2>&1 | Out-String).Trim() }
function Get-Probe([string]$Title) { [FB]::FindWindowW('RiceportFocusProbe', $Title) }
function Get-Address([IntPtr]$Hwnd) { '0x' + ('{0:x}' -f $Hwnd.ToInt64()) }
function Get-Center([IntPtr]$Hwnd) { $r = New-Object FB+R; [void][FB]::GetWindowRect($Hwnd, [ref]$r); @{ X = [int](($r.L + $r.Ri) / 2); Y = [int](($r.T + $r.B) / 2); Rect = $r } }

function Get-State {
    $fg = [FB]::GetForegroundWindow()
    $active = Invoke-Hypr @('activewindow', '-j')
    $model = ''
    if ($active -match '"title":\s*"([^"]*)"') { $model = $Matches[1] }
    @{ Foreground = [FB]::Title($fg); Model = $model }
}

$script:results = New-Object System.Collections.Generic.List[object]
function Test-Case([string]$Name, [string]$Expected, [string]$Note = '') {
    Start-Sleep -Milliseconds $Settle
    $s = Get-State
    $ok = ($s.Foreground -eq $Expected) -and ($s.Model -eq $Expected)
    if ($Expected -eq '*') { $ok = ($s.Foreground -like 'probe-*') -and ($s.Model -like 'probe-*') }
    $script:results.Add([pscustomobject]@{ Caso = $Name; Esperado = $Expected; Windows = $s.Foreground; Dots = $s.Model; Bien = $(if ($ok) { 'SI' } else { 'NO' }); Nota = $Note })
}

function Open-Probe([string]$Title, [string[]]$Extra = @()) {
    $args = @('--title', $Title) + $Extra
    Start-Process -FilePath $probe -ArgumentList $args | Out-Null
    for ($i = 0; $i -lt 40; $i++) { if ((Get-Probe $Title) -ne [IntPtr]::Zero) { break }; Start-Sleep -Milliseconds 100 }
}

function Focus-Probe([string]$Title) {
    Invoke-Hypr @('dispatch', 'focuswindow', "title:^$Title`$") | Out-Null
    Start-Sleep -Milliseconds $Settle
}

function Hover([string]$Title) {
    $c = Get-Center (Get-Probe $Title)
    [void][FB]::SetCursorPos($c.X, $c.Y); [FB]::Nudge()
}

function Click-On([string]$Title) {
    $h = Get-Probe $Title; $c = Get-Center $h
    [void][FB]::SetCursorPos($c.X, $c.Y); [FB]::Nudge(); Start-Sleep -Milliseconds 150
    if ([FB]::Root($c.X, $c.Y) -eq $h) { [FB]::Click() } else { Write-Warning "No click: $Title is not under the cursor" }
}

$events = Join-Path $env:TEMP ('focus-bench-events-' + (Get-Date -Format 'HHmmss') + '.log')
$listener = Start-Process -FilePath $wm -ArgumentList 'events' -RedirectStandardOutput $events -WindowStyle Hidden -PassThru

$cursor = New-Object FB+PT; [void][FB]::GetCursorPos([ref]$cursor)
$original = '1'
if ((Invoke-Hypr @('activeworkspace', '-j')) -match '"id":\s*(-?\d+)') { $original = $Matches[1] }
$empty = $null
foreach ($id in 10, 8, 7, 6, 5, 4) {
    if ($id -eq $Workspace) { continue }
    $ws = Invoke-Hypr @('workspaces', '-j')
    if ($ws -notmatch ('"id":\s*' + $id + ',')) { $empty = $id; break }
}

try {
    Invoke-Hypr @('dispatch', 'workspace', "$Workspace") | Out-Null
    Start-Sleep -Milliseconds $Settle

    Open-Probe 'probe-A'; Test-Case 'Abrir A' 'probe-A'
    Open-Probe 'probe-B'; Test-Case 'Abrir B' 'probe-B'
    Open-Probe 'probe-C'; Test-Case 'Abrir C' 'probe-C'

    Focus-Probe 'probe-C'; Hover 'probe-A'; Test-Case 'Raton sobre A (follow_mouse=1)' 'probe-A'
    Focus-Probe 'probe-C'; Hover 'probe-B'; Test-Case 'Raton sobre B' 'probe-B'
    Focus-Probe 'probe-A'; Click-On 'probe-C'; Test-Case 'Clic en C' 'probe-C'

    Focus-Probe 'probe-C'; Focus-Probe 'probe-A'; Test-Case 'focuswindow A' 'probe-A' 'Hyprland ademas mueve el cursor al centro'
    Invoke-Hypr @('dispatch', 'focuscurrentorlast') | Out-Null; Test-Case 'focuscurrentorlast' 'probe-C'

    Focus-Probe 'probe-B'
    Invoke-Hypr @('dispatch', 'killactive') | Out-Null; Test-Case 'Cerrar B (enfocada)' '*' 'Hyprland: siguiente candidata del layout en el escritorio'
    if ((Get-Probe 'probe-B') -ne [IntPtr]::Zero) { Write-Warning 'probe-B was not closed' }

    $before = (Get-State).Foreground
    if ($empty) {
        Invoke-Hypr @('dispatch', 'workspace', "$empty") | Out-Null; Test-Case "Ir al escritorio vacio $empty" '' 'Hyprland: sin foco'
        Invoke-Hypr @('dispatch', 'workspace', "$Workspace") | Out-Null; Test-Case "Volver al $Workspace" $before 'Hyprland: la ultima enfocada del escritorio'
    }

    Open-Probe 'probe-D' @('--activate-after', '2500'); Focus-Probe 'probe-A'
    Start-Sleep -Milliseconds 2200; Test-Case 'D pide el foco (focus_on_activate=false en end-4)' 'probe-A' 'Hyprland: solo marca urgente'

    Focus-Probe 'probe-A'; Open-Probe 'probe-dialogo' @('--owner', 'probe-A'); Test-Case 'Dialogo de A' 'probe-dialogo'
    $dialog = Get-Probe 'probe-dialogo'; [void][FB]::PostMessageW($dialog, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
    Test-Case 'Cerrar el dialogo' '*' 'Hyprland: siguiente candidata'
}
finally {
    Get-Process riceport-focus-window -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 400
    Invoke-Hypr @('dispatch', 'workspace', $original) | Out-Null
    [void][FB]::SetCursorPos($cursor.X, $cursor.Y)
    Start-Sleep -Milliseconds 500
    if ($listener -and -not $listener.HasExited) { Stop-Process -Id $listener.Id -Force }
}

$script:results | Format-Table -AutoSize -Wrap | Out-String -Width 220
"Eventos de foco registrados: " + @(Select-String -Path $events -Pattern '^activewindowv2>>' -ErrorAction SilentlyContinue).Count
"Registro de eventos: $events"
