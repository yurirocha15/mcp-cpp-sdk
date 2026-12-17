[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Lock,

    [Parameter(Mandatory = $true)]
    [string]$ExpectedCMakeVersion,

    [Parameter(Mandatory = $true)]
    [string]$ExpectedChocolateyVersion,

    [Parameter(Mandatory = $true)]
    [string]$GitHubPath
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

foreach ($versionPin in @($ExpectedCMakeVersion, $ExpectedChocolateyVersion)) {
    if ($versionPin -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') {
        throw 'Release tool version pins must use the numeric major.minor.patch form'
    }
}

$tools = [System.IO.File]::ReadAllText($Lock) | ConvertFrom-Json -AsHashtable
if ((@($tools.Keys | Sort-Object) -join ',') -cne 'chocolatey,cmake') {
    throw 'The release tool lock must name exactly CMake and Chocolatey'
}

function Save-LockedDownload {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Name,

        [Parameter(Mandatory = $true)]
        [string]$ExpectedVersion,

        [Parameter(Mandatory = $true)]
        [string]$Url
    )

    $entry = $tools[$Name]
    if ((@($entry.Keys | Sort-Object) -join ',') -cne 'sha256,version') {
        throw "The $Name lock entry must hold exactly a version and a SHA-256"
    }
    if ($entry.version -cne $ExpectedVersion) {
        throw "The $Name lock does not match its reviewed release version pin"
    }
    if ($entry.sha256 -cnotmatch '^[0-9a-f]{64}$') {
        throw "The $Name lock must hold a lowercase SHA-256"
    }

    $directory = Join-Path $env:RUNNER_TEMP "mcp-cpp-sdk-$Name"
    if (Test-Path -LiteralPath $directory) {
        Remove-Item -LiteralPath $directory -Recurse -Force
    }
    New-Item -ItemType Directory -Path $directory | Out-Null
    $fileName = ([System.Uri]$Url).Segments[-1]
    $file = Join-Path $directory $fileName
    Invoke-WebRequest -Uri $Url -OutFile $file
    $actual = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -cne $entry.sha256) {
        throw "The downloaded $Name does not match its reviewed SHA-256"
    }
    return $file
}

$cmakeName = "cmake-$ExpectedCMakeVersion-windows-x86_64"
$cmakeArchive = Save-LockedDownload `
    -Name 'cmake' `
    -ExpectedVersion $ExpectedCMakeVersion `
    -Url "https://github.com/Kitware/CMake/releases/download/v$ExpectedCMakeVersion/$cmakeName.zip"
$cmakeRoot = Split-Path -Parent $cmakeArchive
[System.IO.Compression.ZipFile]::ExtractToDirectory($cmakeArchive, $cmakeRoot)
$cmakeBin = Join-Path $cmakeRoot "$cmakeName\bin"
$cmakeVersion = & (Join-Path $cmakeBin 'cmake.exe') --version 2>&1 | Out-String
if ($LASTEXITCODE -ne 0 -or
    $cmakeVersion -notmatch "(?m)^cmake version $([regex]::Escape($ExpectedCMakeVersion))\r?$") {
    throw 'The installed CMake does not match the reviewed version'
}

$chocolateyPackage = Save-LockedDownload `
    -Name 'chocolatey' `
    -ExpectedVersion $ExpectedChocolateyVersion `
    -Url "https://github.com/chocolatey/choco/releases/download/$ExpectedChocolateyVersion/chocolatey.$ExpectedChocolateyVersion.nupkg"
# The runner's Chocolatey replaces itself with the verified package from that package's
# folder: --allow-downgrade when the image has a newer version, --force when it has the same.
$choco = (Get-Command -Name 'choco.exe' -CommandType Application | Select-Object -First 1).Source
& $choco upgrade chocolatey --version $ExpectedChocolateyVersion `
    --source (Split-Path -Parent $chocolateyPackage) --allow-downgrade --force --yes --no-progress
if ($LASTEXITCODE -ne 0) {
    throw 'Failed to install the hash-locked Chocolatey client'
}
$chocolateyVersion = (& $choco --version 2>&1 | Out-String).Trim()
if ($LASTEXITCODE -ne 0 -or $chocolateyVersion -cne $ExpectedChocolateyVersion) {
    throw 'The installed Chocolatey client does not match the reviewed version'
}

[System.IO.File]::AppendAllText(
    $GitHubPath,
    "$cmakeBin`n",
    [System.Text.UTF8Encoding]::new($false)
)
