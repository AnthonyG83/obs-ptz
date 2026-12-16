[CmdletBinding()]
param(
    [ValidateSet('x64')]
    [string] $Target = 'x64',
    [ValidateSet('Debug', 'RelWithDebInfo', 'Release', 'MinSizeRel')]
    [string] $Configuration = 'RelWithDebInfo',
    [switch] $Codesign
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
        )
    }

    Remove-Item @RemoveArgs

    # Optional code signing: needs a base64-encoded PFX in WINDOWS_SIGNING_CERT
    # and its password in WINDOWS_SIGNING_CERT_PASSWORD. Skipped silently when
    # they are not available (forks, pull requests).
    $SignTool = $null
    $PfxPath = $null
    $TimestampUrl = 'http://timestamp.digicert.com'
    # Everything that can fail after the PFX is written sits in this try, so
    # the decoded certificate is always removed (matters on self-hosted runners).
    try {
        if ( $Codesign -and $Env:WINDOWS_SIGNING_CERT ) {
            $SignTool = Get-ChildItem -Path "${Env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue `
                | Sort-Object -Property FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
            if ( $SignTool ) {
                if ( "$Env:WINDOWS_SIGNING_CERT_PASSWORD".Contains('"') ) {
                    throw 'WINDOWS_SIGNING_CERT_PASSWORD must not contain a double quote (it cannot be passed to the Inno Setup sign tool).'
                }
                $PfxPath = Join-Path ([System.IO.Path]::GetTempPath()) "codesign-$([guid]::NewGuid()).pfx"
                [System.IO.File]::WriteAllBytes($PfxPath, [System.Convert]::FromBase64String($Env:WINDOWS_SIGNING_CERT))
            } else {
                Log-Warning 'signtool.exe not found, skipping code signing.'
            }
        }

        if ( $PfxPath ) {
            Log-Group "Signing ${ProductName} binaries..."
            $Binaries = Get-ChildItem -Path "${ProjectRoot}/release/${Configuration}" -Include '*.dll', '*.exe' -Recurse
            foreach ( $Binary in $Binaries ) {
                Invoke-External $SignTool sign /fd sha256 /f $PfxPath /p $Env:WINDOWS_SIGNING_CERT_PASSWORD `
                    /tr $TimestampUrl /td sha256 $Binary.FullName
            }
            Log-Group
        }

        Log-Group "Archiving ${ProductName}..."
        $CompressArgs = @{
            Path = (Get-ChildItem -Path "${ProjectRoot}/release/${Configuration}" -Exclude "${OutputName}*.*")
            CompressionLevel = 'Optimal'
            DestinationPath = "${ProjectRoot}/release/${OutputName}.zip"
            Verbose = ($Env:CI -ne $null)
        }
        Compress-Archive -Force @CompressArgs
        Log-Group

        Log-Group "Creating ${ProductName} Installer..."
        $Iscc = "C:\Program Files (x86)\Inno Setup 6\iscc.exe"
        $IsccFile = "${ProjectRoot}/build_${Target}/installer-Windows.iss"
        # Throw an error if the provided path is invalid
        if ( ! ( Test-Path -Path $IsccFile ) ) {
            throw 'InnoSetup install script ${IsccFile} not found. Run the build script or the CMake build and install procedures first.'
        }
        Push-Location -Stack BuildTemp
        Ensure-Location -Path "${ProjectRoot}/release"
        Copy-Item -Path ${Configuration}/${ProductName} -Destination Package -Recurse
        $IsccArgs = @("/O${ProjectRoot}/release", "/F${OutputName}-Installer")
        if ( $PfxPath ) {
            # Inno Setup signs the installer and its uninstaller through this
            # named sign tool ($q = quote, $f = quoted file name). '$' is Inno's
            # escape character, so double any '$' in the password.
            $InnoPassword = $Env:WINDOWS_SIGNING_CERT_PASSWORD -replace '\$', '$$$$'
            $IsccArgs += @(
                '/DSIGN_INSTALLER'
                "/Shallsign=`$q${SignTool}`$q sign /fd sha256 /f `$q${PfxPath}`$q /p `$q${InnoPassword}`$q /tr ${TimestampUrl} /td sha256 `$f"
            )
        }
        Invoke-External ${Iscc} @IsccArgs ${IsccFile}
        Remove-Item -Path Package -Recurse
        Pop-Location -Stack BuildTemp
        Log-Group
    } catch {
        # Delete before re-throwing: the trap above calls exit.
        if ( $PfxPath ) { Remove-Item -Path $PfxPath -Force -ErrorAction SilentlyContinue }
        throw
    } finally {
        if ( $PfxPath ) { Remove-Item -Path $PfxPath -Force -ErrorAction SilentlyContinue }
    }
}

Package
