[CmdletBinding()]
param(
    [ValidateSet('x64')]
    [string] $Target = 'x64',
    [ValidateSet('Debug', 'RelWithDebInfo', 'Release', 'MinSizeRel')]
    [string] $Configuration = 'RelWithDebInfo'
)

$ErrorActionPreference = 'Stop'

if ( $DebugPreference -eq 'Continue' ) {
    $VerbosePreference = 'Continue'
    $InformationPreference = 'Continue'
}

if ( $env:CI -eq $null ) {
    throw "Package-Windows.ps1 requires CI environment"
}

if ( ! ( [System.Environment]::Is64BitOperatingSystem ) ) {
    throw "Packaging script requires a 64-bit system to build and run."
}

if ( $PSVersionTable.PSVersion -lt '7.2.0' ) {
    Write-Warning 'The packaging script requires PowerShell Core 7. Install or upgrade your PowerShell version: https://aka.ms/pscore6'
    exit 2
}

function Package {
    trap {
        Write-Error $_
        exit 2
    }

    $ScriptHome = $PSScriptRoot
    $ProjectRoot = Resolve-Path -Path "$PSScriptRoot/../.."
    $BuildSpecFile = "${ProjectRoot}/buildspec.json"

    $UtilityFunctions = Get-ChildItem -Path $PSScriptRoot/utils.pwsh/*.ps1 -Recurse

    foreach( $Utility in $UtilityFunctions ) {
        Write-Debug "Loading $($Utility.FullName)"
        . $Utility.FullName
    }

    $BuildSpec = Get-Content -Path ${BuildSpecFile} -Raw | ConvertFrom-Json
    $ProductName = $BuildSpec.name
    $ProductVersion = $BuildSpec.version

    $OutputName = "${ProductName}-${ProductVersion}-windows-${Target}"

    $RemoveArgs = @{
        ErrorAction = 'SilentlyContinue'
        Path = @(
            "${ProjectRoot}/release/${ProductName}-*-windows-*.zip"
            "${ProjectRoot}/release/${ProductName}-*-windows-*.exe"
        )
    }

    Remove-Item @RemoveArgs

    Log-Group "Archiving ${ProductName}..."
    $CompressArgs = @{
        Path = (Get-ChildItem -Path "${ProjectRoot}/release/${Configuration}" -Exclude "${OutputName}*.*")
        CompressionLevel = 'Optimal'
        DestinationPath = "${ProjectRoot}/release/${OutputName}.zip"
        Verbose = ($Env:CI -ne $null)
    }
    Compress-Archive -Force @CompressArgs
    Log-Group

    # Portable OBS installs load plugins from <OBS folder>\obs-plugins\64bit
    # and <OBS folder>\data\obs-plugins\<name>, so this zip is extracted
    # straight into the OBS folder.
    Log-Group "Archiving ${ProductName} for portable OBS..."
    $PluginRoot = "${ProjectRoot}/release/${Configuration}/${ProductName}"
    $PortableRoot = "${ProjectRoot}/release/portable"
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $PortableRoot
    New-Item -ItemType Directory -Force "${PortableRoot}/obs-plugins/64bit", "${PortableRoot}/data/obs-plugins/${ProductName}" | Out-Null
    Copy-Item -Path "${PluginRoot}/bin/64bit/*" -Destination "${PortableRoot}/obs-plugins/64bit" -Recurse
    Copy-Item -Path "${PluginRoot}/data/*" -Destination "${PortableRoot}/data/obs-plugins/${ProductName}" -Recurse
    $PortableArgs = @{
        Path = (Get-ChildItem -Path $PortableRoot).FullName
        CompressionLevel = 'Optimal'
        DestinationPath = "${ProjectRoot}/release/${OutputName}-Portable.zip"
        Verbose = ($Env:CI -ne $null)
    }
    Compress-Archive -Force @PortableArgs
    Remove-Item -Recurse -Force $PortableRoot
    Log-Group

    Log-Group "Building ${ProductName} installer..."
    $Iscc = Find-Iscc
    if ( ! $Iscc ) {
        Log-Information 'Inno Setup not found, installing it with Chocolatey...'
        Invoke-External choco install innosetup -y --no-progress
        $Iscc = Find-Iscc
    }
    if ( ! $Iscc ) {
        throw 'Inno Setup (ISCC.exe) is required to build the installer.'
    }

    $IsccArgs = @(
        '/Qp'
        "/DAppVersion=${ProductVersion}"
        "/DAppPublisher=$($BuildSpec.author)"
        "/DAppURL=$($BuildSpec.website)"
        "/DSourceDir=${ProjectRoot}\release\${Configuration}\${ProductName}"
        "/DOutputDir=${ProjectRoot}\release"
        "/DOutputBase=${OutputName}-Installer"
        "${ProjectRoot}\build-aux\installer-windows.iss"
    )
    Invoke-External $Iscc @IsccArgs
    Log-Group
}

function Find-Iscc {
    $Command = Get-Command iscc -ErrorAction SilentlyContinue
    if ( $Command ) { return $Command.Source }
    $Candidates = @(
        "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe"
        "${env:ProgramFiles}\Inno Setup 6\ISCC.exe"
        "${env:LOCALAPPDATA}\Programs\Inno Setup 6\ISCC.exe"
    )
    foreach ( $Candidate in $Candidates ) {
        if ( Test-Path $Candidate ) { return $Candidate }
    }
    return $null
}

Package
