#Requires -Version 5.1
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'dcs-eyes-install-common.ps1')
$installDirectory = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'DcsEyes'
$registryPath = 'SOFTWARE\Khronos\OpenXR\1\ApiLayers\Implicit'
$manifestPath = Join-Path $installDirectory 'dcs-eyes.json'
$dllPath = Join-Path $installDirectory 'dcs_eyes.dll'
$guiPath = Join-Path $installDirectory 'dcs_eyes_gui.py'
$inventory = Join-Path $installDirectory $dcsEyesProfilesName
$helper = Join-Path $installDirectory 'dcs-eyes-exporter.exe'
$commonDirectory = [Environment]::GetFolderPath('CommonApplicationData')

if (Get-Process -Name 'DCS' -ErrorAction SilentlyContinue) {
    throw 'Close DCS World before uninstalling DCS Eyes.'
}
if (Get-Process -Name 'dcs-eyes-exporter' -ErrorAction SilentlyContinue | Where-Object Path -eq $helper) {
    throw 'Wait for the running cockpit exporter to finish before uninstalling DCS Eyes.'
}

foreach ($profile in Get-DcsEyesInstalledProfiles $inventory) {
    $hook = Get-DcsEyesHookPath $profile
    if (Test-DcsEyesHook $hook) {
        [IO.File]::Delete($hook)
        Write-Output "Removed DCS view hook from $hook"
    }
}
[IO.File]::Delete($inventory)

$loaderAlias = Get-DcsEyesLoaderAlias $installDirectory $commonDirectory
$manifestPaths = @($manifestPath)
foreach ($path in @((Get-DcsEyesAsciiPath $installDirectory), $loaderAlias)) {
    if ($path) { $manifestPaths += Join-Path $path 'dcs-eyes.json' }
}
$hive = [Microsoft.Win32.RegistryKey]::OpenBaseKey('CurrentUser', 'Registry64')
try {
    $key = $hive.OpenSubKey($registryPath, $true)
    if ($key) {
        try {
            foreach ($registeredManifest in $manifestPaths) {
                $key.DeleteValue($registeredManifest, $false)
            }
        } finally {
            $key.Dispose()
        }
    }
} finally {
    $hive.Dispose()
}

if (Test-DcsEyesPrivateJunction $loaderAlias $installDirectory) {
    # Delete the verified junction itself, then its private parent, without traversing the target.
    [IO.Directory]::Delete($loaderAlias)
    [IO.Directory]::Delete([IO.Path]::GetDirectoryName($loaderAlias))
}
[IO.File]::Delete((Join-Path $installDirectory $dcsEyesLoaderAliasName))

[IO.File]::Delete($manifestPath)
[IO.File]::Delete($dllPath)
[IO.File]::Delete($guiPath)
[IO.File]::Delete((Join-Path $installDirectory 'deployment.py'))
[IO.File]::Delete((Join-Path $installDirectory 'cockpit_config.py'))
[IO.File]::Delete((Join-Path $installDirectory 'localization.py'))
[IO.File]::Delete((Join-Path $installDirectory 'settings_defaults.py'))
[IO.File]::Delete((Join-Path $installDirectory 'dcs-eyes-defaults.json'))
[IO.File]::Delete((Join-Path $installDirectory 'dcs-eyes.ico'))
[IO.File]::Delete($helper)
[IO.File]::Delete((Join-Path $installDirectory 'JsonCpp-LICENSE.txt'))
foreach ($name in @('F-16C.json', 'FA-18C.json', 'JF-17.json', 'TF-51D.json')) {
    $path = [IO.Path]::Combine($installDirectory, 'cockpits-defaults', $name)
    if ([IO.File]::Exists($path)) {
        [IO.File]::Delete($path)
    }
}
foreach ($name in @('export_cockpit.py', 'edm_reader.py', 'dump_elements.lua')) {
    $path = [IO.Path]::Combine($installDirectory, 'cockpit_exporter', $name)
    if ([IO.File]::Exists($path)) {
        [IO.File]::Delete($path)
    }
}
Write-Output "Unregistered DCS Eyes. Settings, custom cockpit files and logs are kept in $installDirectory."
