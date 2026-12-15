#Requires -Version 5.1
[CmdletBinding()]
param(
    [string] $PackageDirectory,
    [ValidateNotNullOrEmpty()]
    [string[]] $DcsProfilePath,
    [string] $ExporterExecutable,
    [switch] $LayerOnly
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'dcs-eyes-install-common.ps1')
if (-not $PackageDirectory) {
    $PackageDirectory = $PSScriptRoot
}
$installDirectory = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'DcsEyes'
$registryPath = 'SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
$dllName = 'dcs_eyes.dll'
$manifestName = 'dcs-eyes.json'
$configName = 'dcs-eyes.ini'
$factoryDefaultsName = 'dcs-eyes-defaults.json'
$guiName = 'dcs_eyes_gui.py'
$guiFiles = @()
if (-not $LayerOnly) {
    $guiFiles = @($guiName, 'deployment.py', 'cockpit_config.py', 'localization.py', 'settings_defaults.py', 'dcs-eyes.ico')
}
$manifestPath = Join-Path $installDirectory $manifestName
$inventory = Join-Path $installDirectory $dcsEyesProfilesName

$packageFiles = @{}
foreach ($name in @($dllName, $manifestName, $configName, $factoryDefaultsName, $dcsEyesHookName) + $guiFiles) {
    $item = Get-Item -LiteralPath (Join-Path $PackageDirectory $name)
    if ($item.PSIsContainer) {
        throw "Expected a file at '$($item.FullName)'."
    }
    $packageFiles[$name] = $item.FullName
}
$manifest = Get-Content -LiteralPath $packageFiles[$manifestName] -Raw | ConvertFrom-Json
if ($manifest.api_layer.name -ne 'XR_APILAYER_DCS_EYES_gaze_mouse' -or
    $manifest.api_layer.library_path -ne './dcs_eyes.dll') {
    throw 'The package does not contain a valid DCS Eyes manifest.'
}
if (-not (Test-DcsEyesHook $packageFiles[$dcsEyesHookName])) {
    throw 'The package does not contain a valid DCS Eyes view hook.'
}
$defaults = @(Get-ChildItem -LiteralPath (Join-Path $PackageDirectory 'cockpits-defaults') -Filter '*.json' -File)
if (-not $defaults.Count) {
    throw 'The package does not contain the default cockpit configurations.'
}
$helperName = 'dcs-eyes-exporter.exe'
$helperPath = Join-Path $installDirectory $helperName
if (-not $ExporterExecutable) {
    $ExporterExecutable = Join-Path $PackageDirectory $helperName
}

if (Get-Process -Name 'DCS' -ErrorAction SilentlyContinue) {
    throw 'Close DCS World before installing DCS Eyes.'
}
if (Get-Process -Name 'dcs-eyes-exporter' -ErrorAction SilentlyContinue | Where-Object Path -eq $helperPath) {
    throw 'Wait for the running cockpit exporter to finish before installing DCS Eyes.'
}

$installedProfiles = @(Get-DcsEyesInstalledProfiles $inventory)
$profiles = @(Get-DcsEyesProfiles $DcsProfilePath)
$profiles += @($installedProfiles | Where-Object { [IO.Directory]::Exists($_) })
$profiles = @($profiles | Sort-Object -Unique)
foreach ($profile in $profiles) {
    $hook = Get-DcsEyesHookPath $profile
    if (([IO.File]::Exists($hook) -and -not (Test-DcsEyesHook $hook)) -or [IO.Directory]::Exists($hook)) {
        throw "The DCS Eyes view hook would overwrite '$hook'. Move the existing file or choose another profile."
    }
}

[void][IO.Directory]::CreateDirectory($installDirectory)
$commonDirectory = [Environment]::GetFolderPath('CommonApplicationData')
$loaderDirectory = Get-DcsEyesLoaderDirectory $installDirectory $commonDirectory
$loaderManifest = Join-Path $loaderDirectory $manifestName
$configPath = Join-Path $installDirectory $configName
$oldRegistrations = @(Get-DcsEyesOtherRegistrations $registryPath $loaderManifest)
if (-not [IO.File]::Exists($configPath)) {
    $oldSettings = @($oldRegistrations | ForEach-Object { $_.Config } |
                     Where-Object { [IO.File]::Exists($_) } | Sort-Object -Unique)
    if ($oldSettings.Count -eq 1) {
        [IO.File]::Copy($oldSettings[0], $configPath)
        $oldCalibration = Join-Path (Split-Path -Parent $oldSettings[0]) 'dcs-eyes-calibration.ini'
        $newCalibration = Join-Path $installDirectory 'dcs-eyes-calibration.ini'
        if ([IO.File]::Exists($oldCalibration) -and -not [IO.File]::Exists($newCalibration)) {
            [IO.File]::Copy($oldCalibration, $newCalibration)
        }
        Write-Output "Copied settings from $($oldSettings[0])"
    } else {
        [IO.File]::Copy($packageFiles[$configName], $configPath)
    }
} else {
    $previousImplementation = [uint32]0
    if ([IO.File]::Exists($manifestPath)) {
        try {
            $previousLayer = (Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json).api_layer
            if ($previousLayer.name -eq $manifest.api_layer.name) {
                [void][uint32]::TryParse([string]$previousLayer.implementation_version, [ref]$previousImplementation)
            }
        } catch {
            # Missing or unreadable installation metadata can accompany legacy settings.
        }
    }
    if ($previousImplementation -lt 6) {
        Update-DcsEyesCalibration $configPath
    }
}

foreach ($name in @($dllName, $manifestName, $factoryDefaultsName) + $guiFiles) {
    $destination = Join-Path $installDirectory $name
    Write-DcsEyesFile $destination {
        param($stage)
        [IO.File]::Copy($packageFiles[$name], $stage)
    }
}

$defaultDirectory = Join-Path $installDirectory 'cockpits-defaults'
[void][IO.Directory]::CreateDirectory($defaultDirectory)
foreach ($file in $defaults) {
    Write-DcsEyesFile (Join-Path $defaultDirectory $file.Name) {
        param($stage)
        [IO.File]::Copy($file.FullName, $stage)
    }
}
$license = Join-Path $PackageDirectory 'JsonCpp-LICENSE.txt'
if ([IO.File]::Exists($license)) {
    Write-DcsEyesFile (Join-Path $installDirectory 'JsonCpp-LICENSE.txt') {
        param($stage)
        [IO.File]::Copy($license, $stage)
    }
}
if ([IO.File]::Exists($ExporterExecutable) -and $ExporterExecutable -ne $helperPath) {
    Write-DcsEyesFile $helperPath {
        param($stage)
        [IO.File]::Copy($ExporterExecutable, $stage)
    }
}
if (-not $LayerOnly) {
    $sourceTools = Join-Path $PackageDirectory 'cockpit_exporter'
    $destinationTools = Join-Path $installDirectory 'cockpit_exporter'
    [void][IO.Directory]::CreateDirectory($destinationTools)
    foreach ($name in @('export_cockpit.py', 'edm_reader.py', 'panel_origin.py', 'dump_elements.lua')) {
        Write-DcsEyesFile (Join-Path $destinationTools $name) {
            param($stage)
            [IO.File]::Copy((Join-Path $sourceTools $name), $stage)
        }
    }
}

$trackedProfiles = [string[]]@($profiles + $installedProfiles | Sort-Object -Unique)
$dllBytes = [Text.Encoding]::ASCII.GetBytes((Join-Path $loaderDirectory $dllName))
$luaDll = '"' + (($dllBytes | ForEach-Object { '\{0:000}' -f $_ }) -join '') + '"'
$hookSource = [IO.File]::ReadAllText($packageFiles[$dcsEyesHookName])
if (-not $hookSource.Contains('local installed_dll = nil -- DCS Eyes installer path')) {
    throw 'The package hook is missing the installer path field.'
}
$hookSource = $hookSource.Replace('local installed_dll = nil -- DCS Eyes installer path',
                                  "local installed_dll = $luaDll")
Write-DcsEyesFile $inventory {
    param($stage)
    [IO.File]::WriteAllLines($stage, $trackedProfiles)
}
foreach ($profile in $profiles) {
    $hook = Get-DcsEyesHookPath $profile
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($hook))
    Write-DcsEyesFile $hook {
        param($stage)
        [IO.File]::WriteAllText($stage, $hookSource)
    }
    Write-Output "Installed DCS view hook in $hook"
}

$hive = [Microsoft.Win32.RegistryKey]::OpenBaseKey('CurrentUser', 'Registry64')
try {
    $key = $hive.CreateSubKey($registryPath)
    try {
        $key.SetValue($loaderManifest, 0, [Microsoft.Win32.RegistryValueKind]::DWord)
        foreach ($previous in $oldRegistrations) {
            $key.SetValue($previous.Manifest, 1, [Microsoft.Win32.RegistryValueKind]::DWord)
            Write-Output "Disabled old DCS Eyes registration $($previous.Manifest)"
        }
    } finally {
        $key.Dispose()
    }
} finally {
    $hive.Dispose()
}

Write-Output "Installed DCS Eyes in $installDirectory"
Write-Output "Registered OpenXR manifest $loaderManifest"
Write-Output "Settings file $configPath"
if (-not $LayerOnly) {
    Write-Output "Python GUI $(Join-Path $installDirectory $guiName)"
}
