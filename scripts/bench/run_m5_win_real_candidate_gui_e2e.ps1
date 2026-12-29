param(
    [Parameter(Mandatory = $true)][string]$CandidateExe,
    [Parameter(Mandatory = $true)][ValidateSet("ON", "OFF")][string]$RustMode,
    [Parameter(Mandatory = $true)][string]$OutJson
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes

Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class Win32RealInputGuard {
    public const int UOI_FLAGS = 1;
    public const int UOI_NAME = 2;
    public const uint WSF_VISIBLE = 0x0001;
    public const int SM_CXSCREEN = 0;
    public const int SM_CYSCREEN = 1;
    public const int SM_CMONITORS = 80;
    public const int SM_REMOTESESSION = 0x1000;
    public const int LOGPIXELSX = 88;
    public const int LOGPIXELSY = 90;

    public const uint INPUT_MOUSE = 0;
    public const uint INPUT_KEYBOARD = 1;
    public const uint MOUSEEVENTF_MOVE = 0x0001;
    public const uint MOUSEEVENTF_LEFTDOWN = 0x0002;
    public const uint MOUSEEVENTF_LEFTUP = 0x0004;
    public const uint MOUSEEVENTF_ABSOLUTE = 0x8000;
    public const uint KEYEVENTF_KEYUP = 0x0002;
    public const uint KEYEVENTF_UNICODE = 0x0004;

    [StructLayout(LayoutKind.Sequential)]
    public struct USEROBJECTFLAGS {
        public bool fInherit;
        public bool fReserved;
        public uint dwFlags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MOUSEINPUT {
        public int dx;
        public int dy;
        public uint mouseData;
        public uint dwFlags;
        public uint time;
        public IntPtr dwExtraInfo;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct KEYBDINPUT {
        public ushort wVk;
        public ushort wScan;
        public uint dwFlags;
        public uint time;
        public IntPtr dwExtraInfo;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct HARDWAREINPUT {
        public uint uMsg;
        public ushort wParamL;
        public ushort wParamH;
    }

    [StructLayout(LayoutKind.Explicit)]
    public struct INPUTUNION {
        [FieldOffset(0)] public MOUSEINPUT mi;
        [FieldOffset(0)] public KEYBDINPUT ki;
        [FieldOffset(0)] public HARDWAREINPUT hi;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct INPUT {
        public uint type;
        public INPUTUNION u;
    }

    public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint GetCurrentProcessId();

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint GetCurrentThreadId();

    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool ProcessIdToSessionId(uint dwProcessId, out uint pSessionId);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern IntPtr GetProcessWindowStation();

    [DllImport("user32.dll", SetLastError = true)]
    public static extern IntPtr GetThreadDesktop(uint dwThreadId);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool GetUserObjectInformationW(IntPtr hObj, int nIndex, IntPtr pvInfo, uint nLength, out uint lpnLengthNeeded);

    [DllImport("user32.dll")]
    public static extern int GetSystemMetrics(int nIndex);

    [DllImport("user32.dll")]
    public static extern IntPtr GetDC(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern int ReleaseDC(IntPtr hWnd, IntPtr hDC);

    [DllImport("gdi32.dll")]
    public static extern int GetDeviceCaps(IntPtr hdc, int nIndex);

    [DllImport("user32.dll")]
    public static extern uint GetDpiForSystem();

    [DllImport("user32.dll")]
    public static extern uint GetDpiForWindow(IntPtr hwnd);

    [DllImport("user32.dll")]
    public static extern bool EnumWindows(EnumWindowsProc lpEnumFunc, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern bool IsWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool IsWindowVisible(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int GetWindowTextW(IntPtr hWnd, StringBuilder lpString, int nMaxCount);

    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll")]
    public static extern IntPtr GetForegroundWindow();

    [DllImport("user32.dll")]
    public static extern bool SetForegroundWindow(IntPtr hWnd);

    [DllImport("user32.dll")]
    public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern uint SendInput(uint nInputs, INPUT[] pInputs, int cbSize);

    public static string GetObjectName(IntPtr hObj) {
        if (hObj == IntPtr.Zero) return "";
        uint needed = 0;
        IntPtr buf = Marshal.AllocHGlobal(512);
        try {
            if (GetUserObjectInformationW(hObj, UOI_NAME, buf, 512, out needed)) {
                return Marshal.PtrToStringUni(buf) ?? "";
            }
            return "";
        } finally {
            Marshal.FreeHGlobal(buf);
        }
    }

    public static bool IsWindowStationVisible(IntPtr hWinSta) {
        if (hWinSta == IntPtr.Zero) return false;
        uint needed = 0;
        IntPtr buf = Marshal.AllocHGlobal(Marshal.SizeOf(typeof(USEROBJECTFLAGS)));
        try {
            if (GetUserObjectInformationW(hWinSta, UOI_FLAGS, buf, (uint)Marshal.SizeOf(typeof(USEROBJECTFLAGS)), out needed)) {
                USEROBJECTFLAGS uof = (USEROBJECTFLAGS)Marshal.PtrToStructure(buf, typeof(USEROBJECTFLAGS));
                return (uof.dwFlags & WSF_VISIBLE) != 0;
            }
            return false;
        } finally {
            Marshal.FreeHGlobal(buf);
        }
    }

    public static List<IntPtr> FindVisibleWindowsForPid(uint targetPid) {
        var list = new List<IntPtr>();
        EnumWindows((hWnd, lParam) => {
            if (!IsWindowVisible(hWnd)) return true;
            uint pid = 0;
            GetWindowThreadProcessId(hWnd, out pid);
            if (pid == targetPid) {
                RECT r;
                if (GetWindowRect(hWnd, out r) && (r.Right - r.Left) > 40 && (r.Bottom - r.Top) > 40) {
                    list.Add(hWnd);
                }
            }
            return true;
        }, IntPtr.Zero);
        return list;
    }

    public static string GetTitle(IntPtr hWnd) {
        var sb = new StringBuilder(512);
        GetWindowTextW(hWnd, sb, sb.Capacity);
        return sb.ToString();
    }

    public static uint GetOwnerPid(IntPtr hWnd) {
        if (hWnd == IntPtr.Zero) return 0;
        uint pid = 0;
        GetWindowThreadProcessId(hWnd, out pid);
        return pid;
    }

    public static uint SendMouseClickAbs(int physX, int physY, out int lastErr) {
        int cx = GetSystemMetrics(SM_CXSCREEN);
        int cy = GetSystemMetrics(SM_CYSCREEN);
        int absX = Math.Max(0, Math.Min(65535, (int)Math.Round((physX * 65535.0) / Math.Max(1, cx - 1))));
        int absY = Math.Max(0, Math.Min(65535, (int)Math.Round((physY * 65535.0) / Math.Max(1, cy - 1))));
        var inputs = new INPUT[3];
        inputs[0].type = INPUT_MOUSE;
        inputs[0].u.mi.dx = absX;
        inputs[0].u.mi.dy = absY;
        inputs[0].u.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        inputs[1].type = INPUT_MOUSE;
        inputs[1].u.mi.dx = absX;
        inputs[1].u.mi.dy = absY;
        inputs[1].u.mi.dwFlags = MOUSEEVENTF_LEFTDOWN | MOUSEEVENTF_ABSOLUTE;
        inputs[2].type = INPUT_MOUSE;
        inputs[2].u.mi.dx = absX;
        inputs[2].u.mi.dy = absY;
        inputs[2].u.mi.dwFlags = MOUSEEVENTF_LEFTUP | MOUSEEVENTF_ABSOLUTE;
        uint sent = SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(INPUT)));
        lastErr = Marshal.GetLastWin32Error();
        return sent;
    }

    public static uint SendKeyChord(ushort[] modifierVks, ushort mainVk, out int lastErr) {
        int n = (modifierVks.Length + 1) * 2;
        var inputs = new INPUT[n];
        int idx = 0;
        foreach (ushort m in modifierVks) {
            inputs[idx].type = INPUT_KEYBOARD;
            inputs[idx].u.ki.wVk = m;
            idx++;
        }
        inputs[idx].type = INPUT_KEYBOARD;
        inputs[idx].u.ki.wVk = mainVk;
        idx++;
        inputs[idx].type = INPUT_KEYBOARD;
        inputs[idx].u.ki.wVk = mainVk;
        inputs[idx].u.ki.dwFlags = KEYEVENTF_KEYUP;
        idx++;
        for (int i = modifierVks.Length - 1; i >= 0; i--) {
            inputs[idx].type = INPUT_KEYBOARD;
            inputs[idx].u.ki.wVk = modifierVks[i];
            inputs[idx].u.ki.dwFlags = KEYEVENTF_KEYUP;
            idx++;
        }
        uint sent = SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(INPUT)));
        lastErr = Marshal.GetLastWin32Error();
        return sent;
    }

    public static uint SendUnicodeString(string text, out int lastErr) {
        var inputs = new INPUT[text.Length * 2];
        int idx = 0;
        foreach (char ch in text) {
            inputs[idx].type = INPUT_KEYBOARD;
            inputs[idx].u.ki.wScan = (ushort)ch;
            inputs[idx].u.ki.dwFlags = KEYEVENTF_UNICODE;
            idx++;
            inputs[idx].type = INPUT_KEYBOARD;
            inputs[idx].u.ki.wScan = (ushort)ch;
            inputs[idx].u.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            idx++;
        }
        uint sent = SendInput((uint)inputs.Length, inputs, Marshal.SizeOf(typeof(INPUT)));
        lastErr = Marshal.GetLastWin32Error();
        return sent;
    }
}
"@

function Get-SessionProbe {
    $selfPid = [Win32RealInputGuard]::GetCurrentProcessId()
    $sessId = [uint32]0
    $hasSess = [Win32RealInputGuard]::ProcessIdToSessionId($selfPid, [ref]$sessId)
    $hWinSta = [Win32RealInputGuard]::GetProcessWindowStation()
    $stName = [Win32RealInputGuard]::GetObjectName($hWinSta)
    $wsfVis = [Win32RealInputGuard]::IsWindowStationVisible($hWinSta)
    $hDesk = [Win32RealInputGuard]::GetThreadDesktop([Win32RealInputGuard]::GetCurrentThreadId())
    $deskName = [Win32RealInputGuard]::GetObjectName($hDesk)
    $hdc = [Win32RealInputGuard]::GetDC([IntPtr]::Zero)
    $logX = 0; $logY = 0
    if ($hdc -ne [IntPtr]::Zero) {
        $logX = [Win32RealInputGuard]::GetDeviceCaps($hdc, [Win32RealInputGuard]::LOGPIXELSX)
        $logY = [Win32RealInputGuard]::GetDeviceCaps($hdc, [Win32RealInputGuard]::LOGPIXELSY)
        [void][Win32RealInputGuard]::ReleaseDC([IntPtr]::Zero, $hdc)
    }
    $interactive = ($hasSess -and $sessId -ne 0 -and ($stName -ieq "WinSta0") -and $wsfVis -and ($deskName -ieq "Default"))
    return [ordered]@{
        driver_pid = [int]$selfPid
        session_id = if ($hasSess) { [int]$sessId } else { -1 }
        is_service_session_0 = ($hasSess -and $sessId -eq 0)
        window_station = $stName
        wsf_visible = $wsfVis
        desktop_name = $deskName
        sm_remotesession = [Win32RealInputGuard]::GetSystemMetrics([Win32RealInputGuard]::SM_REMOTESESSION)
        sm_cxscreen = [Win32RealInputGuard]::GetSystemMetrics([Win32RealInputGuard]::SM_CXSCREEN)
        sm_cyscreen = [Win32RealInputGuard]::GetSystemMetrics([Win32RealInputGuard]::SM_CYSCREEN)
        sm_cmonitors = [Win32RealInputGuard]::GetSystemMetrics([Win32RealInputGuard]::SM_CMONITORS)
        system_dpi = [int][Win32RealInputGuard]::GetDpiForSystem()
        gdi_logpixels_x = $logX
        gdi_logpixels_y = $logY
        interactive_session_confirmed = $interactive
    }
}

function Assert-CandidateForeground {
    param([uint32]$CandPid, [IntPtr]$PreferredHwnd, [string]$ActionName)
    $sp = Get-SessionProbe
    if (-not $sp.interactive_session_confirmed) {
        throw "INPUT_ABORTED_NON_INTERACTIVE_SESSION($ActionName): session=$($sp.session_id) station=$($sp.window_station) wsf=$($sp.wsf_visible) desk=$($sp.desktop_name)"
    }
    $candSess = [uint32]0
    $okSess = [Win32RealInputGuard]::ProcessIdToSessionId($CandPid, [ref]$candSess)
    if (-not $okSess -or [int]$candSess -ne $sp.session_id) {
        throw "INPUT_ABORTED_SESSION_MISMATCH($ActionName): cand_session=$candSess runner_session=$($sp.session_id)"
    }
    $fg = [Win32RealInputGuard]::GetForegroundWindow()
    $fgPid = [Win32RealInputGuard]::GetOwnerPid($fg)
    if ($fgPid -ne $CandPid -and $PreferredHwnd -ne [IntPtr]::Zero) {
        if ([Win32RealInputGuard]::GetOwnerPid($PreferredHwnd) -ne $CandPid) {
            throw "INPUT_ABORTED_HWND_OWNERSHIP_MISMATCH($ActionName): hwnd_owner=$([Win32RealInputGuard]::GetOwnerPid($PreferredHwnd)) expected=$CandPid"
        }
        [void][Win32RealInputGuard]::ShowWindow($PreferredHwnd, 5)
        [void][Win32RealInputGuard]::SetForegroundWindow($PreferredHwnd)
        Start-Sleep -Milliseconds 180
        $fg = [Win32RealInputGuard]::GetForegroundWindow()
        $fgPid = [Win32RealInputGuard]::GetOwnerPid($fg)
    }
    if ($fgPid -ne $CandPid) {
        throw "INPUT_ABORTED_FOCUS_LOST($ActionName): foreground_pid=$fgPid expected_candidate_pid=$CandPid fg_title='$([Win32RealInputGuard]::GetTitle($fg))'"
    }
    return $fg
}

function Send-GuardedClick {
    param([uint32]$CandPid, [IntPtr]$TargetHwnd, [int]$X, [int]$Y, [string]$ActionName)
    $fg = Assert-CandidateForeground -CandPid $CandPid -PreferredHwnd $TargetHwnd -ActionName $ActionName
    $rect = New-Object Win32RealInputGuard+RECT
    if (-not [Win32RealInputGuard]::GetWindowRect($TargetHwnd, [ref]$rect)) {
        throw "INPUT_ABORTED_NO_WINDOW_RECT($ActionName)"
    }
    if ($X -lt $rect.Left -or $X -gt $rect.Right -or $Y -lt $rect.Top -or $Y -gt $rect.Bottom) {
        throw "INPUT_ABORTED_CLICK_OUTSIDE_OWN_WINDOW($ActionName): click=($X,$Y) rect=($($rect.Left),$($rect.Top),$($rect.Right),$($rect.Bottom))"
    }
    $lastErr = 0
    $sent = [Win32RealInputGuard]::SendMouseClickAbs($X, $Y, [ref]$lastErr)
    if ($sent -ne 3) {
        throw "SENDINPUT_MOUSE_FAILED($ActionName): sent=$sent err=$lastErr"
    }
    return [ordered]@{ action = $ActionName; kind = "SendInput_MouseClick"; x = $X; y = $Y; fg_hwnd = ("0x{0:x}" -f $fg.ToInt64()); fg_pid = [int]$CandPid; events_sent = [int]$sent; last_error = $lastErr }
}

function Send-GuardedChord {
    param([uint32]$CandPid, [IntPtr]$TargetHwnd, [uint16[]]$Mods, [uint16]$Vk, [string]$ActionName)
    $fg = Assert-CandidateForeground -CandPid $CandPid -PreferredHwnd $TargetHwnd -ActionName $ActionName
    $lastErr = 0
    $sent = [Win32RealInputGuard]::SendKeyChord($Mods, $Vk, [ref]$lastErr)
    $expected = ($Mods.Length + 1) * 2
    if ($sent -ne $expected) {
        throw "SENDINPUT_KEY_FAILED($ActionName): sent=$sent expected=$expected err=$lastErr"
    }
    return [ordered]@{ action = $ActionName; kind = "SendInput_KeyChord"; fg_hwnd = ("0x{0:x}" -f $fg.ToInt64()); fg_pid = [int]$CandPid; events_sent = [int]$sent; last_error = $lastErr }
}

function Send-GuardedUnicode {
    param([uint32]$CandPid, [IntPtr]$TargetHwnd, [string]$Text, [string]$ActionName)
    $fg = Assert-CandidateForeground -CandPid $CandPid -PreferredHwnd $TargetHwnd -ActionName $ActionName
    $lastErr = 0
    $sent = [Win32RealInputGuard]::SendUnicodeString($Text, [ref]$lastErr)
    $expected = $Text.Length * 2
    if ($sent -ne $expected) {
        throw "SENDINPUT_UNICODE_FAILED($ActionName): sent=$sent expected=$expected err=$lastErr"
    }
    return [ordered]@{ action = $ActionName; kind = "SendInput_UnicodeText"; char_count = $Text.Length; fg_hwnd = ("0x{0:x}" -f $fg.ToInt64()); fg_pid = [int]$CandPid; events_sent = [int]$sent; last_error = $lastErr }
}

function Wait-CandidateWindow {
    param([uint32]$CandPid, [string]$TitleContains, [int]$TimeoutMs = 15000, [IntPtr]$ExcludeHwnd = [IntPtr]::Zero)
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $TimeoutMs) {
        $wins = [Win32RealInputGuard]::FindVisibleWindowsForPid($CandPid)
        foreach ($h in $wins) {
            if ($ExcludeHwnd -ne [IntPtr]::Zero -and $h -eq $ExcludeHwnd) { continue }
            $t = [Win32RealInputGuard]::GetTitle($h)
            if ([string]::IsNullOrEmpty($TitleContains) -or $t.Contains($TitleContains)) {
                return $h
            }
        }
        Start-Sleep -Milliseconds 120
    }
    return [IntPtr]::Zero
}

function Get-UiaDescendantsRaw {
    param([IntPtr]$Hwnd, [uint32]$CandPid, [int]$MaxNodes = 1500)
    $root = [System.Windows.Automation.AutomationElement]::FromHandle($Hwnd)
    if ($null -eq $root) { return @() }
    if ($root.Current.ProcessId -ne [int]$CandPid) {
        throw "UIA_PID_MISMATCH: element_pid=$($root.Current.ProcessId) expected=$CandPid"
    }
    $walker = [System.Windows.Automation.TreeWalker]::RawViewWalker
    $queue = New-Object System.Collections.Generic.Queue[System.Windows.Automation.AutomationElement]
    $out = New-Object System.Collections.Generic.List[System.Windows.Automation.AutomationElement]
    $queue.Enqueue($root)
    while ($queue.Count -gt 0 -and $out.Count -lt $MaxNodes) {
        $cur = $queue.Dequeue()
        $child = $null
        try { $child = $walker.GetFirstChild($cur) } catch { $child = $null }
        while ($null -ne $child -and $out.Count -lt $MaxNodes) {
            try {
                if ($child.Current.ProcessId -eq [int]$CandPid) {
                    $out.Add($child)
                    $queue.Enqueue($child)
                }
            } catch {}
            try { $child = $walker.GetNextSibling($child) } catch { $child = $null }
        }
    }
    return $out
}

function Find-UiaElement {
    param([IntPtr]$Hwnd, [uint32]$CandPid, [scriptblock]$Predicate)
    foreach ($el in (Get-UiaDescendantsRaw -Hwnd $Hwnd -CandPid $CandPid)) {
        try {
            if (& $Predicate $el) { return $el }
        } catch {}
    }
    return $null
}

function Get-ElementCenter {
    param([System.Windows.Automation.AutomationElement]$El)
    $br = $El.Current.BoundingRectangle
    if ($br.IsEmpty -or $br.Width -le 0 -or $br.Height -le 0) { return $null }
    return @{ x = [int][Math]::Round($br.Left + $br.Width / 2.0); y = [int][Math]::Round($br.Top + $br.Height / 2.0); rect = "$($br.Left),$($br.Top),$($br.Width),$($br.Height)" }
}

function Get-UiaTextAndGridSnapshot {
    param([IntPtr]$Hwnd, [uint32]$CandPid)
    $texts = New-Object System.Collections.Generic.List[string]
    $sampleControls = New-Object System.Collections.Generic.List[object]
    $els = Get-UiaDescendantsRaw -Hwnd $Hwnd -CandPid $CandPid
    foreach ($el in $els) {
        try {
            $nm = $el.Current.Name
            $aid = $el.Current.AutomationId
            $ct = $el.Current.ControlType.ProgrammaticName
            if (-not [string]::IsNullOrWhiteSpace($nm)) { $texts.Add($nm) }
            if ($sampleControls.Count -lt 45 -and (-not [string]::IsNullOrWhiteSpace($nm) -or -not [string]::IsNullOrWhiteSpace($aid))) {
                $sampleControls.Add([ordered]@{ type = $ct; id = $aid; name = if ($nm.Length -gt 80) { $nm.Substring(0, 80) } else { $nm } })
            }
            $vp = $null
            if ($el.TryGetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern, [ref]$vp)) {
                $val = $vp.Current.Value
                if (-not [string]::IsNullOrWhiteSpace($val)) { $texts.Add($val) }
            }
            $gp = $null
            if ($el.TryGetCurrentPattern([System.Windows.Automation.GridPattern]::Pattern, [ref]$gp)) {
                $rc = [Math]::Min(30, [int]$gp.Current.RowCount)
                $cc = [Math]::Min(8, [int]$gp.Current.ColumnCount)
                for ($r = 0; $r -lt $rc; $r++) {
                    for ($c = 0; $c -lt $cc; $c++) {
                        try {
                            $cell = $gp.GetItem($r, $c)
                            if ($null -ne $cell -and -not [string]::IsNullOrWhiteSpace($cell.Current.Name)) {
                                $texts.Add($cell.Current.Name)
                            }
                        } catch {}
                    }
                }
            }
        } catch {}
    }
    $joined = $texts -join "`n"
    $ruleMatches = @([regex]::Matches($joined, '\b[RA]-\d+-\d+\b') | ForEach-Object { $_.Value } | Sort-Object -Unique)
    return [ordered]@{
        element_count = $els.Count
        rule_ids = $ruleMatches
        joined_text = $joined
        sample_controls = $sampleControls.ToArray()
    }
}

function Parse-SarifFile {
    param([string]$Path)
    $meta = [ordered]@{ exists = (Test-Path $Path) }
    if (-not (Test-Path $Path)) {
        $meta["passed"] = $false
        return $meta
    }
    $meta["size_bytes"] = (Get-Item $Path).Length
    $meta["sha256"] = (Get-FileHash -Path $Path -Algorithm SHA256).Hash.ToLowerInvariant()
    $rawTxt = Get-Content -Path $Path -Raw -Encoding UTF8
    $sObj = $rawTxt | ConvertFrom-Json
    $sResults = @($sObj.runs[0].results)
    $sRuleIds = @($sResults | ForEach-Object { [string]$_.ruleId } | Sort-Object -Unique)
    $sFiles = @($sResults | ForEach-Object {
        try { [string]$_.locations[0].physicalLocation.artifactLocation.uri } catch { "" }
    } | Where-Object { -not [string]::IsNullOrWhiteSpace($_) } | Sort-Object -Unique)
    $meta["sarif_version"] = $sObj.version
    $meta["results_count"] = $sResults.Count
    $meta["found_rule_ids"] = $sRuleIds
    $meta["found_file_uris"] = $sFiles
    $meta["has_ctrl_r_added_file"] = (($sFiles | Where-Object { $_ -like "*ctrl_r_added.v*" }).Count -gt 0)
    $meta["has_A_11_1"] = (($sRuleIds | Where-Object { $_ -eq "A-11-1" -or $_ -like "*.A-11-1" }).Count -gt 0)
    $meta["passed"] = ($sObj.version -eq "2.1.0" -and $sResults.Count -gt 0 -and $meta["has_A_11_1"])
    return $meta
}

function Get-HkcuSnapshot {
    $regPath = "HKCU:\Software\FPGAAnalyzer"
    if (-not (Test-Path $regPath)) { return @{ exists = $false } }
    $items = @{}
    Get-ChildItem -Path $regPath -Recurse -ErrorAction SilentlyContinue | ForEach-Object {
        $props = Get-ItemProperty -Path $_.PSPath -ErrorAction SilentlyContinue
        $items[$_.Name] = ($props | Out-String).Trim()
    }
    return @{ exists = $true; items = $items }
}

# --- Main Execution ---
$CandPath = (Resolve-Path $CandidateExe).Path
if ((Split-Path -Leaf $CandPath) -ine "fpga_analyzer.exe") {
    throw "Refusing non-candidate executable: $CandPath (must be real fpga_analyzer.exe)"
}
$CandSha = (Get-FileHash -Path $CandPath -Algorithm SHA256).Hash.ToLowerInvariant()
$CandBytes = (Get-Item $CandPath).Length
$CandVi = (Get-Item $CandPath).VersionInfo
$CandRaw = [System.IO.File]::ReadAllBytes($CandPath)
$CandAscii = [System.Text.Encoding]::ASCII.GetString($CandRaw)
$ForbiddenHooks = @("ScopedAtomicWriteFault", "ScopedTransactionSyncHook", "ScopedRollbackFailureFault", "ScopedDirEnumFault") | Where-Object { $CandAscii.Contains($_) }

$SessionBefore = Get-SessionProbe
$HkcuBefore = Get-HkcuSnapshot

$WorkRoot = Join-Path $env:RUNNER_TEMP ("m5_win_real_cand_e2e_" + $RustMode + "_" + [Guid]::NewGuid().ToString("N").Substring(0, 8))
$IsoSettingsDir = Join-Path $WorkRoot "isolated_settings"
$SynthProjDir = Join-Path $WorkRoot "synth_rtl_project"
$ExportDir = Join-Path $WorkRoot "exports"
New-Item -ItemType Directory -Force -Path $IsoSettingsDir, $SynthProjDir, $ExportDir | Out-Null

@"
module demo(input wire clk, input wire a, output reg q);
  always @(posedge clk) begin
    case (a)
      1'b0: q <= 1'b0;
      1'b0: q <= 1'b1;
    endcase
  end
  initial q = 1'b0;
endmodule
"@ | Set-Content -Encoding UTF8 (Join-Path $SynthProjDir "demo.v")

@"
module write_ctrl(input wire d, output wire y);
  wire unused_sig;
  assign y = d;
endmodule
"@ | Set-Content -Encoding UTF8 (Join-Path $SynthProjDir "write_ctrl.v")

$Actions = New-Object System.Collections.Generic.List[object]
$Failures = New-Object System.Collections.Generic.List[string]
$Proc1 = $null
$Proc2 = $null
$Session1Info = $null
$Session2Info = $null
$ExportChecks = [ordered]@{}
$UiaDiag = $null

try {
    if (-not $SessionBefore.interactive_session_confirmed) {
        throw "NON_INTERACTIVE_SESSION_BLOCKED: session=$($SessionBefore.session_id) station=$($SessionBefore.window_station) wsf=$($SessionBefore.wsf_visible) desktop=$($SessionBefore.desktop_name)"
    }
    if ($ForbiddenHooks.Count -gt 0) {
        throw "CANDIDATE_CONTAINS_FORBIDDEN_TEST_HOOKS: $($ForbiddenHooks -join ',')"
    }

    # --- SESSION 1: Launch REAL fpga_analyzer.exe ---
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $CandPath
    $psi.Arguments = "`"$SynthProjDir`""
    $psi.WorkingDirectory = $WorkRoot
    $psi.UseShellExecute = $false
    $psi.EnvironmentVariables["QT_QPA_PLATFORM"] = "windows"
    $psi.EnvironmentVariables["FPGA_ANALYZER_SETTINGS_DIR"] = $IsoSettingsDir
    if ($psi.EnvironmentVariables.ContainsKey("QT_SCALE_FACTOR")) { $psi.EnvironmentVariables.Remove("QT_SCALE_FACTOR") }
    if ($psi.EnvironmentVariables.ContainsKey("QT_SCREEN_SCALE_FACTORS")) { $psi.EnvironmentVariables.Remove("QT_SCREEN_SCALE_FACTORS") }

    $Proc1 = [System.Diagnostics.Process]::Start($psi)
    $Pid1 = [uint32]$Proc1.Id
    $Hwnd1 = Wait-CandidateWindow -CandPid $Pid1 -TitleContains "FPGA HDL Static Analyzer" -TimeoutMs 20000
    if ($Hwnd1 -eq [IntPtr]::Zero) { throw "Session 1 real candidate window did not appear for PID $Pid1" }

    # Maximize our own candidate window so bottom dock tabs fit strictly inside the 1024x728 work area
    [void][Win32RealInputGuard]::ShowWindow($Hwnd1, 3)
    Start-Sleep -Milliseconds 350

    $rect1 = New-Object Win32RealInputGuard+RECT
    [void][Win32RealInputGuard]::GetWindowRect($Hwnd1, [ref]$rect1)
    $dpi1 = [int][Win32RealInputGuard]::GetDpiForWindow($Hwnd1)
    $fg1 = Assert-CandidateForeground -CandPid $Pid1 -PreferredHwnd $Hwnd1 -ActionName "session1_initial_focus"
    $owner1Alive = ([Win32RealInputGuard]::GetOwnerPid($Hwnd1) -eq $Pid1)
    $fg1Alive = ([Win32RealInputGuard]::GetOwnerPid($fg1) -eq $Pid1)

    $Session1Info = [ordered]@{
        pid = [int]$Pid1
        hwnd_hex = ("0x{0:x}" -f $Hwnd1.ToInt64())
        owner_pid_verified_while_alive = $owner1Alive
        window_title = [Win32RealInputGuard]::GetTitle($Hwnd1)
        window_dpi = $dpi1
        window_rect = "$($rect1.Left),$($rect1.Top),$($rect1.Right),$($rect1.Bottom)"
        foreground_hwnd_hex = ("0x{0:x}" -f $fg1.ToInt64())
        foreground_owner_verified_while_alive = $fg1Alive
    }

    # Wait for initial project analysis via RawView UIA + GridPattern inspection
    $swInit = [System.Diagnostics.Stopwatch]::StartNew()
    $initSnap = $null
    $initSawRules = $false
    while ($swInit.ElapsedMilliseconds -lt 25000) {
        $initSnap = Get-UiaTextAndGridSnapshot -Hwnd $Hwnd1 -CandPid $Pid1
        if ($initSnap.rule_ids -contains "A-11-1") {
            $initSawRules = $true
            break
        }
        Start-Sleep -Milliseconds 350
    }
    $UiaDiag = [ordered]@{
        element_count = if ($null -ne $initSnap) { $initSnap.element_count } else { 0 }
        sample_controls = if ($null -ne $initSnap) { $initSnap.sample_controls } else { @() }
    }
    $Actions.Add([ordered]@{
        step = "session1_open_project_and_initial_analysis_uia"
        passed = $initSawRules
        uia_element_count = $UiaDiag.element_count
        observed_uia_rule_ids = if ($null -ne $initSnap) { $initSnap.rule_ids } else { @() }
    })
    if (-not $initSawRules) { $Failures.Add("session1_open_project_and_initial_analysis_uia") }

    # Helper to trigger File menu export via REAL Win32 SendInput
    function Invoke-RealSendInputExport {
        param([string]$FmtKey, [uint16]$MnemonicVk, [string]$MenuMatchToken, [string]$OutFileName)
        $targetFile = Join-Path $ExportDir $OutFileName
        if (Test-Path $targetFile) { Remove-Item -Force $targetFile }

        $events = New-Object System.Collections.Generic.List[object]
        $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $Hwnd1 -Mods @([uint16]0x12) -Vk ([uint16]0x46) -ActionName "open_file_menu_alt_f_$FmtKey"))
        Start-Sleep -Milliseconds 350
        $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $Hwnd1 -Mods @() -Vk $MnemonicVk -ActionName "select_export_menu_mnemonic_$FmtKey"))

        $dlgHwnd = Wait-CandidateWindow -CandPid $Pid1 -TitleContains "导出" -TimeoutMs 2500 -ExcludeHwnd $Hwnd1
        if ($dlgHwnd -eq [IntPtr]::Zero) {
            $fileMenuEl = Find-UiaElement -Hwnd $Hwnd1 -CandPid $Pid1 -Predicate {
                param($el)
                ($el.Current.Name -like "*文件*") -and (-not $el.Current.BoundingRectangle.IsEmpty)
            }
            if ($null -ne $fileMenuEl) {
                $ptFm = Get-ElementCenter -El $fileMenuEl
                if ($null -ne $ptFm) {
                    $events.Add((Send-GuardedClick -CandPid $Pid1 -TargetHwnd $Hwnd1 -X $ptFm.x -Y $ptFm.y -ActionName "click_file_menu_$FmtKey"))
                    Start-Sleep -Milliseconds 400
                    foreach ($pw in ([Win32RealInputGuard]::FindVisibleWindowsForPid($Pid1))) {
                        $mi = Find-UiaElement -Hwnd $pw -CandPid $Pid1 -Predicate {
                            param($el)
                            ($el.Current.Name -like "*$MenuMatchToken*") -and (-not $el.Current.BoundingRectangle.IsEmpty)
                        }
                        if ($null -ne $mi) {
                            $ptMi = Get-ElementCenter -El $mi
                            if ($null -ne $ptMi) {
                                $events.Add((Send-GuardedClick -CandPid $Pid1 -TargetHwnd $pw -X $ptMi.x -Y $ptMi.y -ActionName "click_export_menuitem_$FmtKey"))
                                break
                            }
                        }
                    }
                    $dlgHwnd = Wait-CandidateWindow -CandPid $Pid1 -TitleContains "导出" -TimeoutMs 5000 -ExcludeHwnd $Hwnd1
                }
            }
        }
        if ($dlgHwnd -eq [IntPtr]::Zero) {
            throw "EXPORT_DIALOG_DID_NOT_OPEN($FmtKey)"
        }
        $dlgTitle = [Win32RealInputGuard]::GetTitle($dlgHwnd)
        $dlgFg = Assert-CandidateForeground -CandPid $Pid1 -PreferredHwnd $dlgHwnd -ActionName "export_dialog_focus_$FmtKey"
        # Capture dialog ownership & foreground proof WHILE dialog is alive!
        $dlgOwnerAlive = ([Win32RealInputGuard]::GetOwnerPid($dlgHwnd) -eq $Pid1)
        $dlgFgAlive = ([Win32RealInputGuard]::GetOwnerPid($dlgFg) -eq $Pid1)

        $editEl = Find-UiaElement -Hwnd $dlgHwnd -CandPid $Pid1 -Predicate {
            param($el)
            ($el.Current.ControlType -eq [System.Windows.Automation.ControlType]::Edit) -and
            (($el.Current.AutomationId -like "*fileNameEdit*") -or ($el.Current.Name -like "*File name*") -or ($el.Current.Name -like "*文件名*"))
        }
        if ($null -eq $editEl) {
            $edits = @(Get-UiaDescendantsRaw -Hwnd $dlgHwnd -CandPid $Pid1 | Where-Object {
                $_.Current.ControlType -eq [System.Windows.Automation.ControlType]::Edit -and (-not $_.Current.BoundingRectangle.IsEmpty)
            })
            if ($edits.Count -gt 0) { $editEl = $edits[-1] }
        }
        if ($null -eq $editEl) { throw "EXPORT_DIALOG_EDIT_NOT_FOUND($FmtKey)" }
        $ptE = Get-ElementCenter -El $editEl
        if ($null -eq $ptE) { throw "EXPORT_DIALOG_EDIT_NO_RECT($FmtKey)" }

        $events.Add((Send-GuardedClick -CandPid $Pid1 -TargetHwnd $dlgHwnd -X $ptE.x -Y $ptE.y -ActionName "focus_export_filename_edit_$FmtKey"))
        Start-Sleep -Milliseconds 150
        $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $dlgHwnd -Mods @([uint16]0x11) -Vk ([uint16]0x41) -ActionName "select_all_filename_$FmtKey"))
        Start-Sleep -Milliseconds 100
        $events.Add((Send-GuardedUnicode -CandPid $Pid1 -TargetHwnd $dlgHwnd -Text $targetFile -ActionName "type_export_path_$FmtKey"))
        Start-Sleep -Milliseconds 250

        $saveBtn = Find-UiaElement -Hwnd $dlgHwnd -CandPid $Pid1 -Predicate {
            param($el)
            ($el.Current.ControlType -eq [System.Windows.Automation.ControlType]::Button) -and
            (($el.Current.Name -eq "保存") -or ($el.Current.Name -eq "Save") -or ($el.Current.Name -like "*保存*") -or ($el.Current.Name -like "*Save*"))
        }
        if ($null -ne $saveBtn) {
            $ptSave = Get-ElementCenter -El $saveBtn
            if ($null -ne $ptSave) {
                $events.Add((Send-GuardedClick -CandPid $Pid1 -TargetHwnd $dlgHwnd -X $ptSave.x -Y $ptSave.y -ActionName "click_save_button_$FmtKey"))
            } else {
                $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $dlgHwnd -Mods @() -Vk ([uint16]0x0D) -ActionName "confirm_export_enter_$FmtKey"))
            }
        } else {
            $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $dlgHwnd -Mods @() -Vk ([uint16]0x0D) -ActionName "confirm_export_enter_$FmtKey"))
        }

        $swRes = [System.Diagnostics.Stopwatch]::StartNew()
        $resHwnd = [IntPtr]::Zero
        $sawSuccessTitle = $false
        while ($swRes.ElapsedMilliseconds -lt 10000) {
            $wins = [Win32RealInputGuard]::FindVisibleWindowsForPid($Pid1)
            foreach ($w in $wins) {
                if ($w -eq $Hwnd1 -or $w -eq $dlgHwnd) { continue }
                $snapW = Get-UiaTextAndGridSnapshot -Hwnd $w -CandPid $Pid1
                if ($snapW.joined_text -match "导出成功") {
                    $resHwnd = $w
                    $sawSuccessTitle = $true
                    break
                }
            }
            if ($sawSuccessTitle) { break }
            Start-Sleep -Milliseconds 200
        }
        if ($resHwnd -ne [IntPtr]::Zero) {
            $okBtn = Find-UiaElement -Hwnd $resHwnd -CandPid $Pid1 -Predicate {
                param($el)
                ($el.Current.ControlType -eq [System.Windows.Automation.ControlType]::Button) -and
                (($el.Current.Name -eq "确定") -or ($el.Current.Name -eq "OK") -or ($el.Current.AutomationId -like "*primary*"))
            }
            if ($null -ne $okBtn) {
                $ptOk = Get-ElementCenter -El $okBtn
                if ($null -ne $ptOk) {
                    $events.Add((Send-GuardedClick -CandPid $Pid1 -TargetHwnd $resHwnd -X $ptOk.x -Y $ptOk.y -ActionName "click_export_result_ok_$FmtKey"))
                } else {
                    $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $resHwnd -Mods @() -Vk ([uint16]0x0D) -ActionName "dismiss_export_result_$FmtKey"))
                }
            } else {
                $events.Add((Send-GuardedChord -CandPid $Pid1 -TargetHwnd $resHwnd -Mods @() -Vk ([uint16]0x0D) -ActionName "dismiss_export_result_$FmtKey"))
            }
            Start-Sleep -Milliseconds 350
        }
        return [ordered]@{
            format = $FmtKey
            target_file = $targetFile
            dialog_hwnd_hex = ("0x{0:x}" -f $dlgHwnd.ToInt64())
            dialog_title = $dlgTitle
            dialog_owner_verified_while_alive = $dlgOwnerAlive
            dialog_fg_verified_while_alive = $dlgFgAlive
            result_dialog_saw_success = $sawSuccessTitle
            file_exists = (Test-Path $targetFile)
            input_events = $events.ToArray()
        }
    }

    # --- CAUSAL PROOF FOR Ctrl+R RE-ANALYSIS ---
    # 1) Export baseline SARIF BEFORE mutating project (must NOT contain ctrl_r_added.v)
    $expSarifBefore = Invoke-RealSendInputExport -FmtKey "sarif_before_ctrl_r" -MnemonicVk ([uint16]0x53) -MenuMatchToken "SARIF" -OutFileName "m5_real_cand_before_ctrl_r.sarif"
    $sarifBeforeMeta = Parse-SarifFile -Path $expSarifBefore.target_file
    $ExportChecks["sarif_before_ctrl_r"] = $sarifBeforeMeta

    # 2) Add a brand-new RTL file ctrl_r_added.v with deterministic violations into the isolated project
    @"
module ctrl_r_added(input wire clk, input wire d, output reg q);
  always @(posedge clk) q = d;
  initial q = 1'b0;
endmodule
"@ | Set-Content -Encoding UTF8 (Join-Path $SynthProjDir "ctrl_r_added.v")

    # 3) Trigger REAL Win32 SendInput Ctrl+R on mainHwnd (strictly foreground-guarded!)
    $evCtrlR = Send-GuardedChord -CandPid $Pid1 -TargetHwnd $Hwnd1 -Mods @([uint16]0x11) -Vk ([uint16]0x52) -ActionName "trigger_reanalysis_ctrl_r"
    $swRe = [System.Diagnostics.Stopwatch]::StartNew()
    $reSnap = $null
    $reSawNewFileInUia = $false
    while ($swRe.ElapsedMilliseconds -lt 20000) {
        Start-Sleep -Milliseconds 400
        $reSnap = Get-UiaTextAndGridSnapshot -Hwnd $Hwnd1 -CandPid $Pid1
        if ($reSnap.joined_text -match "ctrl_r_added\.v") {
            $reSawNewFileInUia = $true
            break
        }
    }

    # 4) Export SARIF, HTML, CSV AFTER Ctrl+R via REAL Win32 SendInput and prove causal delta!
    $expSarifAfter = Invoke-RealSendInputExport -FmtKey "sarif_after_ctrl_r" -MnemonicVk ([uint16]0x53) -MenuMatchToken "SARIF" -OutFileName "m5_real_cand_after_ctrl_r.sarif"
    $sarifAfterMeta = Parse-SarifFile -Path $expSarifAfter.target_file
    $ExportChecks["sarif_after_ctrl_r"] = $sarifAfterMeta

    $ctrlRCausalOk = (
        $expSarifBefore.result_dialog_saw_success -and
        $sarifBeforeMeta["passed"] -and
        (-not $sarifBeforeMeta["has_ctrl_r_added_file"]) -and
        $expSarifAfter.result_dialog_saw_success -and
        $sarifAfterMeta["passed"] -and
        $sarifAfterMeta["has_ctrl_r_added_file"] -and
        ($sarifAfterMeta["results_count"] -gt $sarifBeforeMeta["results_count"]) -and
        ($sarifAfterMeta["sha256"] -ne $sarifBeforeMeta["sha256"]) -and
        $reSawNewFileInUia
    )
    $Actions.Add([ordered]@{
        step = "session1_trigger_reanalysis_sendinput_ctrl_r_causal_delta"
        passed = $ctrlRCausalOk
        input_event = $evCtrlR
        saw_ctrl_r_added_in_uia = $reSawNewFileInUia
        before_results_count = $sarifBeforeMeta["results_count"]
        after_results_count = $sarifAfterMeta["results_count"]
        before_has_ctrl_r_added = $sarifBeforeMeta["has_ctrl_r_added_file"]
        after_has_ctrl_r_added = $sarifAfterMeta["has_ctrl_r_added_file"]
        before_sha256 = $sarifBeforeMeta["sha256"]
        after_sha256 = $sarifAfterMeta["sha256"]
        export_before = $expSarifBefore
        export_after = $expSarifAfter
    })
    if (-not $ctrlRCausalOk) { $Failures.Add("session1_trigger_reanalysis_sendinput_ctrl_r_causal_delta") }

    # Export HTML & CSV after Ctrl+R (must also reflect ctrl_r_added.v!)
    $expHtml = Invoke-RealSendInputExport -FmtKey "html" -MnemonicVk ([uint16]0x48) -MenuMatchToken "HTML" -OutFileName "m5_real_cand.html"
    $expCsv  = Invoke-RealSendInputExport -FmtKey "csv"  -MnemonicVk ([uint16]0x43) -MenuMatchToken "CSV"  -OutFileName "m5_real_cand.csv"

    $htmlPath = $expHtml.target_file
    $htmlMeta = [ordered]@{ exists = (Test-Path $htmlPath) }
    if (Test-Path $htmlPath) {
        $htmlMeta["size_bytes"] = (Get-Item $htmlPath).Length
        $htmlMeta["sha256"] = (Get-FileHash -Path $htmlPath -Algorithm SHA256).Hash.ToLowerInvariant()
        $hTxt = Get-Content -Path $htmlPath -Raw -Encoding UTF8
        $htmlMeta["has_html_tags"] = ($hTxt -match "(?is)<html.*</html>")
        $htmlMeta["contains_A_11_1"] = ($hTxt -match "A-11-1")
        $htmlMeta["contains_ctrl_r_added_v"] = ($hTxt -match "ctrl_r_added\.v")
        $htmlMeta["passed"] = ($expHtml.result_dialog_saw_success -and $htmlMeta["has_html_tags"] -and $htmlMeta["contains_A_11_1"] -and $htmlMeta["contains_ctrl_r_added_v"])
    } else { $htmlMeta["passed"] = $false }
    $ExportChecks["html"] = $htmlMeta

    $csvPath = $expCsv.target_file
    $csvMeta = [ordered]@{ exists = (Test-Path $csvPath) }
    if (Test-Path $csvPath) {
        $csvMeta["size_bytes"] = (Get-Item $csvPath).Length
        $csvMeta["sha256"] = (Get-FileHash -Path $csvPath -Algorithm SHA256).Hash.ToLowerInvariant()
        $cLines = @(Get-Content -Path $csvPath -Encoding UTF8 | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
        $cJoined = $cLines -join "`n"
        $csvMeta["line_count"] = $cLines.Count
        $csvMeta["contains_demo_v"] = ($cJoined -match "demo\.v")
        $csvMeta["contains_write_ctrl_v"] = ($cJoined -match "write_ctrl\.v")
        $csvMeta["contains_ctrl_r_added_v"] = ($cJoined -match "ctrl_r_added\.v")
        $csvMeta["passed"] = ($expCsv.result_dialog_saw_success -and $cLines.Count -ge 4 -and $csvMeta["contains_demo_v"] -and $csvMeta["contains_write_ctrl_v"] -and $csvMeta["contains_ctrl_r_added_v"])
    } else { $csvMeta["passed"] = $false }
    $ExportChecks["csv"] = $csvMeta

    $Actions.Add([ordered]@{ step = "session1_export_html_via_sendinput"; passed = $htmlMeta["passed"]; export = $expHtml })
    $Actions.Add([ordered]@{ step = "session1_export_csv_via_sendinput";  passed = $csvMeta["passed"];  export = $expCsv })
    if (-not $htmlMeta["passed"]) { $Failures.Add("session1_export_html_via_sendinput") }
    if (-not $csvMeta["passed"])  { $Failures.Add("session1_export_csv_via_sendinput") }

    # --- VIEW / INSPECT RESULTS VIA REAL Win32 SendInput MOUSE CLICKS ---
    # Note: Qt checkable QPushButtons in exclusive QButtonGroup expose RadioButton/CheckBox/Button in UIA -> match by AutomationId or Name without restricting ControlType to Button!
    $statsBtn = Find-UiaElement -Hwnd $Hwnd1 -CandPid $Pid1 -Predicate {
        param($el)
        (($el.Current.AutomationId -like "*statisticsNavigation*") -or ($el.Current.Name -like "*代码规模与度量*")) -and
        (-not $el.Current.BoundingRectangle.IsEmpty)
    }
    $statsClickOk = $false
    $statsSawFiles = $false
    $evStatsClick = $null
    if ($null -ne $statsBtn) {
        $pt = Get-ElementCenter -El $statsBtn
        if ($null -ne $pt) {
            $evStatsClick = Send-GuardedClick -CandPid $Pid1 -TargetHwnd $Hwnd1 -X $pt.x -Y $pt.y -ActionName "click_statistics_nav_button"
            Start-Sleep -Milliseconds 500
            $snapStats = Get-UiaTextAndGridSnapshot -Hwnd $Hwnd1 -CandPid $Pid1
            $statsSawFiles = ($snapStats.joined_text -match "demo\.v") -and ($snapStats.joined_text -match "write_ctrl\.v") -and ($snapStats.joined_text -match "ctrl_r_added\.v")
            $statsClickOk = $statsSawFiles
        }
    }
    $Actions.Add([ordered]@{
        step = "session1_view_statistics_via_sendinput_click"
        passed = $statsClickOk
        matched_control_type = if ($null -ne $statsBtn) { $statsBtn.Current.ControlType.ProgrammaticName } else { "" }
        input_event = $evStatsClick
        saw_all_3_files_in_uia = $statsSawFiles
    })
    if (-not $statsClickOk) { $Failures.Add("session1_view_statistics_via_sendinput_click") }

    $anaBtn = Find-UiaElement -Hwnd $Hwnd1 -CandPid $Pid1 -Predicate {
        param($el)
        (($el.Current.AutomationId -like "*analysisNavigation*") -or ($el.Current.Name -like "*规则违规*")) -and
        (-not $el.Current.BoundingRectangle.IsEmpty)
    }
    $evAnaClick = $null
    $backOk = $false
    if ($null -ne $anaBtn) {
        $ptA = Get-ElementCenter -El $anaBtn
        if ($null -ne $ptA) {
            $evAnaClick = Send-GuardedClick -CandPid $Pid1 -TargetHwnd $Hwnd1 -X $ptA.x -Y $ptA.y -ActionName "click_analysis_nav_button"
            Start-Sleep -Milliseconds 450
            $backOk = $true
        }
    }
    $violItem = Find-UiaElement -Hwnd $Hwnd1 -CandPid $Pid1 -Predicate {
        param($el)
        ($el.Current.Name -match "A-11-1|ctrl_r_added\.v") -and (-not $el.Current.BoundingRectangle.IsEmpty)
    }
    $evRowClick = $null
    $rowInspectOk = $false
    if ($null -ne $violItem) {
        $ptV = Get-ElementCenter -El $violItem
        if ($null -ne $ptV) {
            $evRowClick = Send-GuardedClick -CandPid $Pid1 -TargetHwnd $Hwnd1 -X $ptV.x -Y $ptV.y -ActionName "click_violation_row"
            Start-Sleep -Milliseconds 400
            $snapAfterClick = Get-UiaTextAndGridSnapshot -Hwnd $Hwnd1 -CandPid $Pid1
            $rowInspectOk = ($backOk -and ($snapAfterClick.joined_text -match "initial|A-11-1|ctrl_r_added"))
        }
    }
    $Actions.Add([ordered]@{ step = "session1_inspect_violation_row_via_sendinput"; passed = $rowInspectOk; back_click = $evAnaClick; row_click = $evRowClick })
    if (-not $rowInspectOk) { $Failures.Add("session1_inspect_violation_row_via_sendinput") }

    # Normal graceful close of Session 1 via REAL Win32 SendInput Alt+F4
    $evClose1 = Send-GuardedChord -CandPid $Pid1 -TargetHwnd $Hwnd1 -Mods @([uint16]0x12) -Vk ([uint16]0x73) -ActionName "session1_graceful_close_alt_f4"
    $exited1 = $Proc1.WaitForExit(15000)
    $rc1 = if ($exited1) { $Proc1.ExitCode } else { -1 }
    Start-Sleep -Milliseconds 350
    $lingering1 = @(Get-Process -Name "fpga_analyzer", "yosys" -ErrorAction SilentlyContinue | Where-Object { $_.Id -eq $Pid1 })
    $close1Ok = ($exited1 -and $rc1 -eq 0 -and $lingering1.Count -eq 0)
    $Actions.Add([ordered]@{ step = "session1_graceful_close_sendinput_alt_f4"; passed = $close1Ok; input_event = $evClose1; exited = $exited1; exit_code = $rc1; lingering_count = $lingering1.Count })
    if (-not $close1Ok) { $Failures.Add("session1_graceful_close_sendinput_alt_f4") }

    $IsoIniPath = Join-Path $IsoSettingsDir "FPGAHDLStaticAnalyzer.ini"
    $IsoIniExists1 = (Test-Path $IsoIniPath)
    $IsoIniSha1 = if ($IsoIniExists1) { (Get-FileHash -Path $IsoIniPath -Algorithm SHA256).Hash.ToLowerInvariant() } else { "" }

    # --- SESSION 2: Real Restart of REAL fpga_analyzer.exe (Fresh PID!) ---
    $Proc2 = [System.Diagnostics.Process]::Start($psi)
    $Pid2 = [uint32]$Proc2.Id
    $Hwnd2 = Wait-CandidateWindow -CandPid $Pid2 -TitleContains "FPGA HDL Static Analyzer" -TimeoutMs 20000
    if ($Hwnd2 -eq [IntPtr]::Zero) { throw "Session 2 restart window did not appear for PID $Pid2" }
    [void][Win32RealInputGuard]::ShowWindow($Hwnd2, 3)
    Start-Sleep -Milliseconds 350

    $dpi2 = [int][Win32RealInputGuard]::GetDpiForWindow($Hwnd2)
    $fg2 = Assert-CandidateForeground -CandPid $Pid2 -PreferredHwnd $Hwnd2 -ActionName "session2_restart_focus"
    # Capture ownership & foreground proof WHILE Hwnd2 is ALIVE (BEFORE Alt+F4!)
    $owner2Alive = ([Win32RealInputGuard]::GetOwnerPid($Hwnd2) -eq $Pid2)
    $fg2Alive = ([Win32RealInputGuard]::GetOwnerPid($fg2) -eq $Pid2)

    $swR2 = [System.Diagnostics.Stopwatch]::StartNew()
    $r2Snap = $null
    $r2SawRulesAndNewFile = $false
    while ($swR2.ElapsedMilliseconds -lt 25000) {
        $r2Snap = Get-UiaTextAndGridSnapshot -Hwnd $Hwnd2 -CandPid $Pid2
        if (($r2Snap.rule_ids -contains "A-11-1") -and ($r2Snap.joined_text -match "ctrl_r_added\.v")) {
            $r2SawRulesAndNewFile = $true
            break
        }
        Start-Sleep -Milliseconds 350
    }

    $evClose2 = Send-GuardedChord -CandPid $Pid2 -TargetHwnd $Hwnd2 -Mods @([uint16]0x12) -Vk ([uint16]0x73) -ActionName "session2_graceful_close_alt_f4"
    $exited2 = $Proc2.WaitForExit(15000)
    $rc2 = if ($exited2) { $Proc2.ExitCode } else { -1 }
    Start-Sleep -Milliseconds 350
    $lingering2 = @(Get-Process -Name "fpga_analyzer", "yosys" -ErrorAction SilentlyContinue | Where-Object { $_.Id -eq $Pid2 })

    $Session2Info = [ordered]@{
        pid = [int]$Pid2
        pid_distinct_from_session1 = ($Pid2 -ne $Pid1)
        hwnd_hex = ("0x{0:x}" -f $Hwnd2.ToInt64())
        owner_pid_verified_while_alive = $owner2Alive
        foreground_owner_verified_while_alive = $fg2Alive
        window_dpi = $dpi2
        observed_uia_rule_ids = if ($null -ne $r2Snap) { $r2Snap.rule_ids } else { @() }
        saw_ctrl_r_added_in_uia = $r2SawRulesAndNewFile
        isolated_ini_exists = (Test-Path $IsoIniPath)
        isolated_ini_sha256_after_session1 = $IsoIniSha1
        graceful_exit = $exited2
        exit_code = $rc2
        lingering_count = $lingering2.Count
    }
    $restartOk = (
        $Pid2 -ne $Pid1 -and $owner2Alive -and $fg2Alive -and
        $r2SawRulesAndNewFile -and $exited2 -and $rc2 -eq 0 -and
        $lingering2.Count -eq 0 -and $IsoIniExists1
    )
    $Actions.Add([ordered]@{ step = "session2_real_restart_and_graceful_close"; passed = $restartOk; input_event = $evClose2; detail = $Session2Info })
    if (-not $restartOk) { $Failures.Add("session2_real_restart_and_graceful_close") }
}
catch {
    $Failures.Add("exception: $($_.Exception.Message)")
}
finally {
    foreach ($p in @($Proc1, $Proc2)) {
        if ($null -ne $p -and -not $p.HasExited) {
            try { $p.Kill() } catch {}
        }
    }
    $HkcuAfter = Get-HkcuSnapshot
    $HkcuUntouched = (($HkcuBefore | ConvertTo-Json -Depth 5 -Compress) -eq ($HkcuAfter | ConvertTo-Json -Depth 5 -Compress))
    if (-not $HkcuUntouched) { $Failures.Add("hkcu_registry_modified") }

    $Report = [ordered]@{
        captured_at_utc = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        verification_class = "real_candidate_fpga_analyzer_exe_external_win32_sendinput_and_uia"
        environment_class = "github_hosted_windows_2022_interactive_desktop_session_not_physical_monitor"
        rust_mode = $RustMode
        candidate_binary = [ordered]@{
            filename = (Split-Path -Leaf $CandPath)
            size_bytes = $CandBytes
            sha256 = $CandSha
            product_version = $CandVi.ProductVersion
            file_version = $CandVi.FileVersion
            is_prerelease = [bool]$CandVi.IsPreRelease
            forbidden_test_hooks_found = @($ForbiddenHooks)
        }
        desktop_session = $SessionBefore
        isolated_settings_dir_used = $true
        hkcu_registry_untouched = $HkcuUntouched
        session1 = $Session1Info
        session2_restart = $Session2Info
        uia_diagnostics = $UiaDiag
        independent_exports_verification = $ExportChecks
        actions = $Actions.ToArray()
        failures = $Failures.ToArray()
        all_passed = ($Failures.Count -eq 0)
    }

    $OutDir = Split-Path -Parent $OutJson
    if ($OutDir -and -not (Test-Path $OutDir)) { New-Item -ItemType Directory -Force -Path $OutDir | Out-Null }
    $Report | ConvertTo-Json -Depth 8 | Set-Content -Encoding UTF8 $OutJson
    Write-Host ($Report | ConvertTo-Json -Depth 4)
    if (Test-Path $WorkRoot) { Remove-Item -Recurse -Force $WorkRoot -ErrorAction SilentlyContinue }
    if ($Failures.Count -gt 0) { exit 1 }
}
exit 0
