$dcsEyesHookName = 'dcs-eyes-view.lua'
$dcsEyesHookMarker = '-- DCS Eyes Saved Games view hook'
$dcsEyesProfilesName = 'dcs-eyes-hook-profiles.txt'
$dcsEyesLoaderAliasName = 'dcs-eyes-loader-alias.txt'

if ([Console]::IsOutputRedirected) {
    [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
}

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

function Get-DcsEyesNativePaths {
    if ($script:dcsEyesNativePaths) { return $script:dcsEyesNativePaths }
    # Windows PowerShell's Add-Type compiler can fail when its TEMP path contains Unicode.
    $assemblyName = [Reflection.AssemblyName]::new('DcsEyes.NativePaths')
    $access = [Reflection.Emit.AssemblyBuilderAccess]::Run
    $assembly = if ($PSVersionTable.PSEdition -eq 'Core') {
        [Reflection.Emit.AssemblyBuilder]::DefineDynamicAssembly($assemblyName, $access)
    } else {
        [AppDomain]::CurrentDomain.DefineDynamicAssembly($assemblyName, $access)
    }
    $module = $assembly.DefineDynamicModule($assemblyName.Name)
    $native = $module.DefineType('DcsEyes.NativePaths')
    $attributes = [Reflection.MethodAttributes]'Public,Static,PinvokeImpl'
    $managed = [Reflection.CallingConventions]::Standard
    $calling = [Runtime.InteropServices.CallingConvention]::Winapi
    $wide = [Runtime.InteropServices.CharSet]::Unicode
    $knownFolder = $native.DefinePInvokeMethod('SHGetKnownFolderPath', 'shell32.dll', $attributes,
        $managed, [int], [type[]]@([guid].MakeByRefType(), [uint32], [IntPtr], [IntPtr].MakeByRefType()), $calling, $wide)
    $shortPath = $native.DefinePInvokeMethod('GetShortPathNameW', 'kernel32.dll', $attributes,
        $managed, [uint32], [type[]]@([string], [Text.StringBuilder], [uint32]), $calling, $wide)
    foreach ($method in @($knownFolder, $shortPath)) {
        $method.SetImplementationFlags($method.GetMethodImplementationFlags() -bor [Reflection.MethodImplAttributes]::PreserveSig)
    }
    $script:dcsEyesNativePaths = $native.CreateType()
    return $script:dcsEyesNativePaths
}

function Get-DcsEyesSavedGames {
    $native = Get-DcsEyesNativePaths
    $id = [guid]'4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4'
    $path = [IntPtr]::Zero
    try {
        [Runtime.InteropServices.Marshal]::ThrowExceptionForHR(
            $native::SHGetKnownFolderPath([ref]$id, 0x4000, [IntPtr]::Zero, [ref]$path))
        [Runtime.InteropServices.Marshal]::PtrToStringUni($path)
    } finally {
        [Runtime.InteropServices.Marshal]::FreeCoTaskMem($path)
    }
}

function Get-DcsEyesAsciiPath([string] $Path) {
    # OpenXR passes UTF-8 paths to narrow filesystem APIs, and Lua 5.1 loads DLLs with LoadLibraryA.
    # A semicolon is also interpreted as a path separator by the OpenXR loader on Windows.
    if ($Path -and $Path -notmatch '[^\x20-\x7e]|;') { return $Path }
    $native = Get-DcsEyesNativePaths
    $size = $native::GetShortPathNameW($Path, $null, 0)
    if (-not $size) { return }
    $buffer = [Text.StringBuilder]::new([int]$size)
    $length = $native::GetShortPathNameW($Path, $buffer, $size)
    if (-not $length -or $length -ge $size) { return }
    $short = $buffer.ToString()
    if ($short -and $short -notmatch '[^\x20-\x7e]|;') { return $short }
}

function Get-DcsEyesLoaderAlias([string] $InstallDirectory, [string] $CommonDirectory) {
    $record = Join-Path $InstallDirectory $dcsEyesLoaderAliasName
    if ([IO.File]::Exists($record)) {
        $id = [IO.File]::ReadAllText($record).Trim()
        if ($id -cmatch '^[a-f0-9]{32}$') {
            $common = Get-DcsEyesAsciiPath $CommonDirectory
            if ($common) { return [IO.Path]::Combine($common, "DcsEyes-$id", 'layer') }
        }
    }
}

function Test-DcsEyesPrivateJunction([string] $Alias, [string] $Directory) {
    if (-not $Alias -or -not [IO.Directory]::Exists($Alias)) { return $false }
    $parent = Get-Item -LiteralPath ([IO.Path]::GetDirectoryName($Alias)) -Force
    if ($parent.Attributes -band [IO.FileAttributes]::ReparsePoint) { return $false }
    if ($PSVersionTable.PSEdition -eq 'Core') {
        $acl = [IO.FileSystemAclExtensions]::GetAccessControl($parent)
    } else {
        $acl = $parent.GetAccessControl()
    }
    $user = [Security.Principal.WindowsIdentity]::GetCurrent().User
    if (-not $acl.AreAccessRulesProtected -or $acl.GetOwner([Security.Principal.SecurityIdentifier]) -ne $user) {
        return $false
    }
    $item = Get-Item -LiteralPath $Alias -Force
    if ($item.LinkType -ne 'Junction') { return $false }
    $target = [string]($item.Target | Select-Object -First 1)
    if ($target.StartsWith('\\?\') -or $target.StartsWith('\??\')) { $target = $target.Substring(4) }
    return $target.TrimEnd('\') -eq $Directory.TrimEnd('\')
}

function New-DcsEyesPrivateDirectory([string] $CommonDirectory) {
    $common = Get-DcsEyesAsciiPath $CommonDirectory
    if (-not $common) { throw 'Could not find an ASCII path for the shared Windows data folder.' }
    $id = [Guid]::NewGuid().ToString('N')
    $parent = Join-Path $common "DcsEyes-$id"
    $user = [Security.Principal.WindowsIdentity]::GetCurrent().User
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetOwner($user)
    $acl.SetAccessRuleProtection($true, $false)
    foreach ($sid in @($user, [Security.Principal.SecurityIdentifier]::new('S-1-5-18'),
                       [Security.Principal.SecurityIdentifier]::new('S-1-5-32-544'))) {
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new(
            $sid, 'FullControl', 'ContainerInherit, ObjectInherit', 'None', 'Allow'))
    }
    if ($PSVersionTable.PSEdition -eq 'Core') {
        [void][IO.FileSystemAclExtensions]::CreateDirectory($acl, $parent)
    } else {
        [void][IO.Directory]::CreateDirectory($parent, $acl)
    }
    [pscustomobject]@{ Path = $parent; Id = $id }
}

function New-DcsEyesPrivateJunction([string] $Directory, [string] $CommonDirectory) {
    $private = New-DcsEyesPrivateDirectory $CommonDirectory
    $parent = $private.Path
    $alias = Join-Path $parent 'layer'
    try {
        [void](New-Item -ItemType Junction -Path $alias -Value $Directory)
        if (-not (Test-DcsEyesPrivateJunction $alias $Directory)) {
            throw 'Could not verify the private DCS Eyes directory junction.'
        }
    } catch {
        if (Test-DcsEyesPrivateJunction $alias $Directory) { [IO.Directory]::Delete($alias) }
        if ([IO.Directory]::Exists($parent) -and -not @(Get-ChildItem -LiteralPath $parent -Force).Count) {
            [IO.Directory]::Delete($parent)
        }
        throw
    }
    [pscustomobject]@{ Path = $alias; Id = $private.Id }
}

function Get-DcsEyesLoaderDirectory([string] $InstallDirectory, [string] $CommonDirectory) {
    $alias = Get-DcsEyesLoaderAlias $InstallDirectory $CommonDirectory
    if (Test-DcsEyesPrivateJunction $alias $InstallDirectory) { return $alias }
    $ascii = Get-DcsEyesAsciiPath $InstallDirectory
    if ($ascii) { return $ascii }

    # Short names are optional. Use a private NTFS junction while keeping files in Local AppData.
    $junction = New-DcsEyesPrivateJunction $InstallDirectory $CommonDirectory
    try {
        Write-DcsEyesFile (Join-Path $InstallDirectory $dcsEyesLoaderAliasName) {
            param($stage)
            [IO.File]::WriteAllText($stage, $junction.Id)
        }
    } catch {
        [IO.Directory]::Delete($junction.Path)
        [IO.Directory]::Delete([IO.Path]::GetDirectoryName($junction.Path))
        throw
    }
    return $junction.Path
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
