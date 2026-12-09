$dcsEyesHookName = 'dcs-eyes-view.lua'
$dcsEyesHookMarker = '-- DCS Eyes Saved Games view hook'
$dcsEyesProfilesName = 'dcs-eyes-hook-profiles.txt'

function Get-DcsEyesOtherRegistrations([string] $RegistryPath, [string] $CanonicalManifest) {
    $hive = [Microsoft.Win32.RegistryKey]::OpenBaseKey('CurrentUser', 'Registry64')
    try {
        $key = $hive.OpenSubKey($RegistryPath)
        if (-not $key) { return }
        try {
            foreach ($name in $key.GetValueNames()) {
                if ($name -eq $CanonicalManifest -or -not [IO.Path]::IsPathRooted($name) -or
                    $key.GetValueKind($name) -ne [Microsoft.Win32.RegistryValueKind]::DWord -or
                    $key.GetValue($name) -ne 0 -or -not [IO.File]::Exists($name)) {
                    continue
                }
                try {
                    $layer = (Get-Content -LiteralPath $name -Raw | ConvertFrom-Json).api_layer
                    if ($layer.name -eq 'XR_APILAYER_DCS_EYES_gaze_mouse' -and
                        [IO.Path]::GetFileName($layer.library_path) -eq 'dcs_eyes.dll') {
                        $parent = [IO.Path]::GetDirectoryName($name)
                        $dll = [IO.Path]::GetFullPath([IO.Path]::Combine($parent, $layer.library_path))
                        [pscustomobject]@{ Manifest = $name; Config = [IO.Path]::Combine(
                            [IO.Path]::GetDirectoryName($dll), 'dcs-eyes.ini') }
                    }
                } catch {
                    # Leave unrelated or unreadable manifests alone.
                }
            }
        } finally {
            $key.Dispose()
        }
    } finally {
        $hive.Dispose()
    }
}

function Get-DcsEyesSavedGames {
    if (-not ('DcsEyes.KnownFolders' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

namespace DcsEyes {
    public static class KnownFolders {
        [DllImport("shell32.dll", ExactSpelling = true)]
        private static extern int SHGetKnownFolderPath(ref Guid id, uint flags, IntPtr token, out IntPtr path);

        public static string SavedGames() {
            Guid id = new Guid("4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4");
            IntPtr path;
            int result = SHGetKnownFolderPath(ref id, 0x4000, IntPtr.Zero, out path);
            try {
                Marshal.ThrowExceptionForHR(result);
                return Marshal.PtrToStringUni(path);
            } finally {
                Marshal.FreeCoTaskMem(path);
            }
        }
    }
}
'@
    }
    [DcsEyes.KnownFolders]::SavedGames()
}

function Get-DcsEyesProfiles([string[]] $ExplicitPaths) {
    $profiles = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $savedGames = Get-DcsEyesSavedGames
    if ([IO.Directory]::Exists($savedGames)) {
        foreach ($directory in Get-ChildItem -LiteralPath $savedGames -Directory) {
            $profile = $directory.FullName
            if ($directory.Name -in @('DCS', 'DCS.openbeta') -or
                ([IO.File]::Exists((Join-Path $profile 'Config\options.lua')) -and
                 [IO.File]::Exists((Join-Path $profile 'Logs\dcs.log')))) {
                [void]$profiles.Add($profile)
            }
        }
    }
    foreach ($path in $ExplicitPaths) {
        $profile = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($path)
        if (-not [IO.Path]::IsPathRooted($profile) -or [IO.File]::Exists($profile)) {
            throw "Expected a DCS Saved Games profile directory at '$path'."
        }
        [void]$profiles.Add([IO.Path]::GetFullPath($profile))
    }
    if ($profiles.Count -eq 0) {
        [void]$profiles.Add((Join-Path $savedGames 'DCS'))
    }
    $profiles
}

function Get-DcsEyesInstalledProfiles([string] $Inventory) {
    if ([IO.File]::Exists($Inventory)) {
        [IO.File]::ReadAllLines($Inventory) | Where-Object { $_ -and [IO.Path]::IsPathRooted($_) }
    }
}

function Get-DcsEyesHookPath([string] $Profile) {
    [IO.Path]::Combine($Profile, 'Scripts', 'Hooks', $dcsEyesHookName)
}

function Test-DcsEyesHook([string] $Path) {
    if (-not [IO.File]::Exists($Path)) {
        return $false
    }
    $reader = [IO.File]::OpenText($Path)
    try {
        return $reader.ReadLine() -ceq $dcsEyesHookMarker
    } finally {
        $reader.Dispose()
    }
}

function Write-DcsEyesFile([string] $Destination, [scriptblock] $WriteStagedFile) {
    $directory = [IO.Path]::GetDirectoryName($Destination)
    $stagedFile = Join-Path $directory ([IO.Path]::GetRandomFileName())
    try {
        & $WriteStagedFile $stagedFile
        if ([IO.File]::Exists($Destination)) {
            [IO.File]::Replace($stagedFile, $Destination, [System.Management.Automation.Language.NullString]::Value)
        } else {
            [IO.File]::Move($stagedFile, $Destination)
        }
    } finally {
        [IO.File]::Delete($stagedFile)
    }
}

function Update-DcsEyesCalibration([string] $ConfigPath) {
    $bytes = [IO.File]::ReadAllBytes($ConfigPath)
    # Latin-1 preserves all bytes of BOM-less ANSI or UTF-8 files.
    $encoding = [Text.Encoding]::GetEncoding(28591)
    $bomSize = 0
    if ($bytes.Length -ge 4 -and $bytes[0] -eq 255 -and $bytes[1] -eq 254 -and $bytes[2] -eq 0 -and $bytes[3] -eq 0) {
        $encoding = [Text.UTF32Encoding]::new($false, $true, $true)
        $bomSize = 4
    } elseif ($bytes.Length -ge 4 -and $bytes[0] -eq 0 -and $bytes[1] -eq 0 -and $bytes[2] -eq 254 -and $bytes[3] -eq 255) {
        $encoding = [Text.UTF32Encoding]::new($true, $true, $true)
        $bomSize = 4
    } elseif ($bytes.Length -ge 2 -and $bytes[0] -eq 255 -and $bytes[1] -eq 254) {
        $encoding = [Text.UnicodeEncoding]::new($false, $true, $true)
        $bomSize = 2
    } elseif ($bytes.Length -ge 2 -and $bytes[0] -eq 254 -and $bytes[1] -eq 255) {
        $encoding = [Text.UnicodeEncoding]::new($true, $true, $true)
        $bomSize = 2
    } elseif ($bytes.Length -ge 3 -and $bytes[0] -eq 239 -and $bytes[1] -eq 187 -and $bytes[2] -eq 191) {
        $bomSize = 3
    }
    try {
        $text = $encoding.GetString($bytes, $bomSize, $bytes.Length - $bomSize)
    } catch [Text.DecoderFallbackException] {
        return
    }

    $sections = [regex]::Matches($text, '(?m)^[\t ]*\[(?<name>[^\]\r\n]+)\][^\r\n]*')
    $gaze = @($sections | Where-Object { $_.Groups['name'].Value.Trim() -eq 'Gaze' })
    if ($gaze.Count -ne 1) { return }
    $start = $gaze[0].Index + $gaze[0].Length
    $end = $text.Length
    foreach ($section in $sections) {
        if ($section.Index -ge $start) {
            $end = $section.Index
            break
        }
    }

    $entries = [regex]::Matches($text.Substring($start, $end - $start),
        '(?im)^[\t ]*(?<key>Offset[XY]|Scale[XY])[\t ]*=[\t ]*(?<value>[^\r\n;#]*?)[\t ]*(?:[;#][^\r\n]*)?\r?$')
    if ($entries.Count -ne 4) { return }
    $old = @{ OffsetX = 0; OffsetY = 0; ScaleX = 1; ScaleY = 1 }
    $new = @{ OffsetX = '-0.05'; OffsetY = '0'; ScaleX = '1.2'; ScaleY = '1.3' }
    $seen = @{}
    foreach ($entry in $entries) {
        $key = $entry.Groups['key'].Value
        $parsed = 0.0
        if ($seen.ContainsKey($key) -or
            -not [double]::TryParse($entry.Groups['value'].Value, [Globalization.NumberStyles]::Float,
                [Globalization.CultureInfo]::InvariantCulture, [ref]$parsed) -or $parsed -ne $old[$key]) {
            return
        }
        $seen[$key] = $true
    }

    for ($index = $entries.Count - 1; $index -ge 0; $index--) {
        $entry = $entries[$index]
        $key = $entry.Groups['key'].Value
        if ($key -eq 'OffsetY') { continue }
        $value = $entry.Groups['value']
        $text = $text.Remove($start + $value.Index, $value.Length).Insert($start + $value.Index, $new[$key])
    }
    $body = $encoding.GetBytes($text)
    $updated = [byte[]]::new($bomSize + $body.Length)
    [Buffer]::BlockCopy($bytes, 0, $updated, 0, $bomSize)
    [Buffer]::BlockCopy($body, 0, $updated, $bomSize, $body.Length)
    Write-DcsEyesFile $ConfigPath {
        param($stage)
        [IO.File]::WriteAllBytes($stage, $updated)
    }
    Write-Output 'Updated the previous default gaze calibration.'
}
