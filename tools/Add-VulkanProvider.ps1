param(
    [Parameter(Mandatory = $true)][string]$Stage,
    [string]$ArchivePath
)

$ErrorActionPreference = 'Stop'
$releaseUrl = 'https://github.com/FakeMichau/dlssg-to-xefg/releases/download/build-6/dlssg-to-xefg-6.zip'
$expectedHash = '8EDB7357EC92E22BD4CC4415E943504893AD22B405450A60BB060A6E4496ED5A'
$download = if (!$ArchivePath) {
    Join-Path ([IO.Path]::GetTempPath()) ('xefg-build-6-' + [Guid]::NewGuid().ToString('N') + '.zip')
}

try {
    if ($download) {
        Invoke-WebRequest -Uri $releaseUrl -OutFile $download -TimeoutSec 60
        $ArchivePath = $download
    }

    $archiveFile = Get-Item -LiteralPath $ArchivePath
    $actualHash = (Get-FileHash -LiteralPath $archiveFile.FullName -Algorithm SHA256).Hash
    if ($actualHash -ne $expectedHash) {
        throw 'The Vulkan provider archive does not match the published Build 6 checksum.'
    }

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($archiveFile.FullName)
    try {
        $provider = $archive.GetEntry('dlssg_to_xefg_intel_is_better.dll')
        $license = $archive.GetEntry('LICENSE')
        if (!$provider -or !$license) {
            throw 'Build 6 must contain the provider DLL and its license.'
        }

        $destination = Join-Path $Stage 'XeMFG Vulkan\dlssg'
        New-Item -ItemType Directory -Path $destination -Force | Out-Null
        foreach ($entry in @($provider, $license)) {
            [IO.Compression.ZipFileExtensions]::ExtractToFile(
                $entry, (Join-Path $destination $entry.Name), $true)
        }
        @'
FakeMichau/dlssg-to-xefg Build 6 (1ba21ee8b802b8940792ae180c302b474423de9b)
This provider is distributed unchanged under its bundled GPL-3.0 license.
Release: https://github.com/FakeMichau/dlssg-to-xefg/releases/tag/build-6
Source and build instructions: https://github.com/FakeMichau/dlssg-to-xefg/tree/build-6
'@ | Set-Content -LiteralPath (Join-Path $destination 'SOURCE.txt') -Encoding utf8
    }
    finally {
        $archive.Dispose()
    }
}
finally {
    if ($download -and (Test-Path -LiteralPath $download)) {
        Remove-Item -LiteralPath $download
    }
}
