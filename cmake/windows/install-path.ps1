# Adds a directory to PATH (or, with -Remove, takes it out): the machine's
# PATH when run elevated, otherwise the current user's; -Scope User or
# -Scope Machine names one.  Run by `cmake --install'
# (cmake/windows/install.cmake), and by the installer and uninstaller, which
# keep a copy as <prefix>\bin\rampart-path.ps1.
#
# The value is read and written unexpanded, with the type it had, so entries
# such as %SystemRoot%\system32 stay as they are, and nothing is written when
# the directory is already there.  Programs already running keep their PATH;
# new ones started from Explorer see the change at once.
param(
    [Parameter(Mandatory = $true)][string]$Dir,
    [switch]$Remove,
    [ValidateSet('Auto', 'User', 'Machine')][string]$Scope = 'Auto'
)
$ErrorActionPreference = 'Stop'

$Dir = $Dir.Trim().TrimEnd('\')
if ($Dir -eq '' -or $Dir.Contains(';')) { Write-Error "not a usable directory name: '$Dir'"; exit 1 }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if ($Scope -eq 'Machine' -and -not $admin) { Write-Error "changing the machine's PATH needs an elevated prompt"; exit 1 }
if ($Scope -eq 'Machine' -or ($Scope -eq 'Auto' -and $admin)) {
    $root = [Microsoft.Win32.Registry]::LocalMachine
    $sub = 'SYSTEM\CurrentControlSet\Control\Session Manager\Environment'
    $which = "the machine's PATH"
} else {
    $root = [Microsoft.Win32.Registry]::CurrentUser
    $sub = 'Environment'
    $which = "your PATH"
}

$key = $root.OpenSubKey($sub, $true)
if ($null -eq $key) { Write-Error "cannot open the registry key that holds PATH"; exit 1 }
try {
    $cur = $key.GetValue('Path', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    $kind = [Microsoft.Win32.RegistryValueKind]::ExpandString
    if ($null -ne $cur) { $kind = $key.GetValueKind('Path') } else { $cur = '' }
    $cur = [string]$cur

    $want = $Dir.ToLowerInvariant()
    $keep = New-Object System.Collections.Generic.List[string]
    $found = $false
    foreach ($e in $cur.Split(';')) {
        if ($e.Trim().TrimEnd('\').ToLowerInvariant() -eq $want) {
            $found = $true
            if ($Remove) { continue }
        }
        $keep.Add($e)
    }

    if ($Remove) {
        if (-not $found) { Write-Output "$Dir is not in $which"; exit 0 }
        $new = [string]::Join(';', $keep)
    } else {
        if ($found) { Write-Output "$Dir is already in $which"; exit 0 }
        if ($cur -eq '' -or $cur.EndsWith(';')) { $new = $cur + $Dir } else { $new = $cur + ';' + $Dir }
    }
    $key.SetValue('Path', $new, $kind)
} finally {
    $key.Close()
}

# tell running programs (Explorer, so new consoles) that the environment changed
$sig = '[DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Auto)] public static extern IntPtr SendMessageTimeout(IntPtr hWnd, uint Msg, UIntPtr wParam, string lParam, uint fuFlags, uint uTimeout, out UIntPtr lpdwResult);'
try {
    $t = Add-Type -MemberDefinition $sig -Name RpEnvNotify -Namespace RpInstall -PassThru
    $r = [UIntPtr]::Zero
    [void]$t::SendMessageTimeout([IntPtr]0xffff, 0x1A, [UIntPtr]::Zero, 'Environment', 2, 5000, [ref]$r)
} catch { }

if ($Remove) { Write-Output "removed $Dir from $which" }
else { Write-Output "added $Dir to $which (open a new console to use it)" }
exit 0
