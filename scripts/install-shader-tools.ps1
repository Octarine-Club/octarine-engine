# Install or verify the Octarine Engine offline shader toolchain bundle on Windows.
# Default: downloads OctarineEngine-<version>-shader-tools-windows.zip from GitHub Releases
# into %USERPROFILE%\.cache\octarine\shader-tools (auto-discovered by CMake and ShaderHotReload).
param(
    [switch]$Check,
    [switch]$FromUpstream,
    [string]$Version = $(if ($env:OCTARINE_SHADER_TOOLS_VERSION) { $env:OCTARINE_SHADER_TOOLS_VERSION } else { "latest" }),
    [string]$Repo = $(if ($env:OCTARINE_ENGINE_REPO) { $env:OCTARINE_ENGINE_REPO } else { "Octarine-Club/octarine-engine" }),
    [string]$Dest = $(if ($env:OCTARINE_SHADER_TOOLS_DIR) { $env:OCTARINE_SHADER_TOOLS_DIR } else { Join-Path $HOME ".cache\octarine\shader-tools" }),
    [string]$SlangVersion = $(if ($env:OCTARINE_SLANG_VERSION) { $env:OCTARINE_SLANG_VERSION } else { "2025.24.2" })
)

$ErrorActionPreference = "Stop"
$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")

function Find-ShaderTool([string]$Name) {
    $candidates = @(
        (Join-Path $Dest "bin"),
        $Dest,
        (Join-Path $RepoRoot "build\tools\octarine-shaderc\bin")
    )
    if ($env:VULKAN_SDK) { $candidates += (Join-Path $env:VULKAN_SDK "bin") }
    foreach ($dir in $candidates) {
        $p = Join-Path $dir "$Name.exe"
        if (Test-Path $p) { return $p }
    }
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

function Test-ShaderTools {
    $missing = @()
    foreach ($t in @("octarine-shaderc", "slangc", "shadercross", "glslc", "spirv-val")) {
        $found = Find-ShaderTool $t
        if ($found) {
            Write-Host ("  [ok]      {0,-18} -> {1}" -f $t, $found)
        } else {
            Write-Host ("  [missing] {0,-18}" -f $t)
            $missing += $t
        }
    }
    foreach ($opt in @("slangd", "dxc")) {
        $found = Find-ShaderTool $opt
        if ($found) { Write-Host ("  [ok]      {0,-18} -> {1} (optional)" -f $opt, $found) }
    }
    return ($missing.Count -eq 0)
}

if ($Check) {
    if (Test-ShaderTools) {
        Write-Host "All required shader toolchain CLIs are available."
        exit 0
    }
    Write-Host "`nRun '.\scripts\install-shader-tools.ps1' to download the prebuilt bundle into $Dest."
    exit 1
}

New-Item -ItemType Directory -Force -Path $Dest | Out-Null

if (-not $FromUpstream) {
    $apiUrl = if ($Version -eq "latest") {
        "https://api.github.com/repos/$Repo/releases/latest"
    } else {
        $tag = if ($Version.StartsWith("v")) { $Version } else { "v$Version" }
        "https://api.github.com/repos/$Repo/releases/tags/$tag"
    }
    try {
        $release = Invoke-RestMethod -Uri $apiUrl -Headers @{ "User-Agent" = "octarine-install-shader-tools" }
        $asset = $release.assets | Where-Object { $_.name -like "*-shader-tools-windows.zip" } | Select-Object -First 1
    } catch {
        $asset = $null
    }
    if ($asset) {
        $zip = Join-Path $env:TEMP "octarine-shader-tools-windows.zip"
        Write-Host "Downloading $($asset.browser_download_url) ..."
        Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $zip
        Expand-Archive -Path $zip -DestinationPath $Dest -Force
        Remove-Item $zip -Force
        Write-Host "Installed shader toolchain bundle into $Dest (auto-discovered by CMake and ShaderHotReload)."
        [void](Test-ShaderTools)
        exit 0
    }
    Write-Error "No published shader-tools-windows.zip release asset found for $Repo ($Version). Re-run with -FromUpstream or publish via package.yml."
    exit 1
}

if (-not (Find-ShaderTool "slangc")) {
    $url = "https://github.com/shader-slang/slang/releases/download/v$SlangVersion/slang-$SlangVersion-windows-x86_64.zip"
    $zip = Join-Path $Dest "slang.zip"
    Write-Host "Fetching Slang $SlangVersion -> $Dest ..."
    Invoke-WebRequest -Uri $url -OutFile $zip
    Expand-Archive -Path $zip -DestinationPath $Dest -Force
    Remove-Item $zip -Force
}

[void](Test-ShaderTools)
