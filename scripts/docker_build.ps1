<#
.SYNOPSIS
    Build and test smart-cabin_c- for Orange Pi 4 Pro (ARM64 / Debian 12) using Docker.

.EXAMPLE
    # Build all 6 binaries (auto-builds Docker image on first run)
    .\scripts\docker_build.ps1

    # Build a single binary
    .\scripts\docker_build.ps1 -Targets face_recog_app

    # Run all unit tests inside the ARM64 container
    .\scripts\docker_build.ps1 -Action test

    # Clean build outputs
    .\scripts\docker_build.ps1 -Action clean

    # Verify ELF arch and shared library dependencies
    .\scripts\docker_build.ps1 -Action verify
#>
[CmdletBinding()]
param(
    [ValidateSet("build", "test", "image", "clean", "verify", "shell")]
    [string]$Action = "build",

    [string[]]$Targets = @("all"),

    [string]$AiSdkDir = $(if ($env:SMART_CABIN_AI_SDK) { $env:SMART_CABIN_AI_SDK } else { Join-Path $HOME "Downloads\ai-sdk" }),

    [int]$Jobs = 0,

    [string]$ImageTag = "smart-cabin-builder:bookworm-arm64",

    [switch]$InstallLintTools,

    [switch]$RebuildImage
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$Dockerfile = Join-Path $RepoRoot "docker\Dockerfile.arm64"

function Assert-DockerAvailable {
    if (-not (Get-Command docker -ErrorAction SilentlyContinue)) {
        throw "Docker CLI not found in PATH. Please install/start Docker Desktop."
    }
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $null = & docker info 2>&1
        $ok = ($LASTEXITCODE -eq 0)
    } finally {
        $ErrorActionPreference = $prev
    }
    if (-not $ok) {
        throw "Docker daemon is not reachable. Please start Docker Desktop."
    }
}

function Assert-AiSdkLayout {
    param([string]$SdkPath)
    if (-not (Test-Path $SdkPath)) {
        throw "ai-sdk directory not found at '$SdkPath'. Pass -AiSdkDir <path> or set SMART_CABIN_AI_SDK."
    }
    $required = @(
        "examples\libawnn_viplite\awnn_lib.c",
        "examples\libawnn_viplite\awnn_quantize.c",
        "viplite-tina\lib\aarch64-none-linux-gnu\v2.0\inc\vip_lite.h",
        "viplite-tina\lib\aarch64-none-linux-gnu\v2.0\inc\vip_lite_common.h",
        "viplite-tina\lib\aarch64-none-linux-gnu\v2.0\libVIPhal.so",
        "viplite-tina\lib\aarch64-none-linux-gnu\v2.0\libNBGlinker.so"
    )
    foreach ($rel in $required) {
        $full = Join-Path $SdkPath $rel
        if (-not (Test-Path $full)) {
            throw "Missing expected SDK file: $full"
        }
    }
}

function Build-BuilderImage {
    $lintArg = if ($InstallLintTools) { "1" } else { "0" }
    Write-Host "==> Building Docker image $ImageTag (linux/arm64)..." -ForegroundColor Cyan
    & docker build --platform linux/arm64 `
        --build-arg "INSTALL_LINT_TOOLS=$lintArg" `
        -f $Dockerfile `
        -t $ImageTag `
        (Join-Path $RepoRoot "docker")
    if ($LASTEXITCODE -ne 0) {
        throw "Docker image build failed (exit code $LASTEXITCODE)."
    }
}

function Ensure-BuilderImage {
    if ($RebuildImage) {
        Build-BuilderImage
        return
    }
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $null = & docker image inspect $ImageTag 2>&1
        $exists = ($LASTEXITCODE -eq 0)
    } finally {
        $ErrorActionPreference = $prev
    }
    if (-not $exists) {
        Build-BuilderImage
    }
}

function Invoke-InBuilder {
    param(
        [string]$SdkPath,
        [string[]]$ContainerCmd,
        [switch]$Interactive
    )
    $resolvedSdk = (Resolve-Path $SdkPath).Path
    $dockerArgs = @(
        "run", "--rm",
        "--platform", "linux/arm64",
        "-v", "${RepoRoot}:/workspace",
        "-v", "${resolvedSdk}:/home/orangepi/ai-sdk:ro",
        "-w", "/workspace"
    )
    if ($Interactive) {
        $dockerArgs += "-it"
    }
    $dockerArgs += $ImageTag
    $dockerArgs += $ContainerCmd

    & docker @dockerArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Container command failed (exit code $LASTEXITCODE)."
    }
}

function Ensure-Arm64Binfmt {
    $arch = (& docker info --format '{{.Architecture}}' 2>$null).Trim()
    if ($arch -eq "aarch64" -or $arch -eq "arm64") {
        return
    }
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $binfmtOut = (& docker run --privileged --rm tonistiigi/binfmt 2>&1) | Out-String
        $hasArm64 = ($LASTEXITCODE -eq 0) -and ($binfmtOut -match 'qemu-aarch64')
    } finally {
        $ErrorActionPreference = $prev
    }
    if (-not $hasArm64) {
        Write-Host "==> Registering QEMU arm64 binfmt emulator..." -ForegroundColor Cyan
        & docker run --privileged --rm tonistiigi/binfmt --install arm64 | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "Failed to register arm64 binfmt emulator (exit code $LASTEXITCODE)."
        }
    }
}

function Resolve-SafeJobs {
    param([int]$RequestedJobs)
    if ($RequestedJobs -gt 0) {
        return $RequestedJobs
    }
    $cpuStr = (& docker info --format '{{.NCPU}}' 2>$null).Trim()
    $memStr = (& docker info --format '{{.MemTotal}}' 2>$null).Trim()
    $cpus = 2
    $memBytes = 0L
    [void][int]::TryParse($cpuStr, [ref]$cpus)
    [void][long]::TryParse($memStr, [ref]$memBytes)
    $memMb = if ($memBytes -gt 0) { [int]([Math]::Floor($memBytes / 1048576.0)) } else { 2048 }
    # Each QEMU ARM64 g++ job compiling OpenCV headers needs ~400-650 MB RAM.
    $byRam = [Math]::Max(1, [int][Math]::Floor($memMb / 700))
    $byCpu = [Math]::Max(1, $cpus)
    return [Math]::Min(6, [Math]::Min($byRam, $byCpu))
}

Assert-DockerAvailable
Ensure-Arm64Binfmt
$Jobs = Resolve-SafeJobs -RequestedJobs $Jobs

if ($Action -eq "image") {
    Build-BuilderImage
    exit 0
}

Assert-AiSdkLayout -SdkPath $AiSdkDir
Ensure-BuilderImage

switch ($Action) {
    "build" {
        $targetStr = ($Targets -join " ")
        Write-Host "==> Compiling ARM64 target(s): $targetStr (-j$Jobs)" -ForegroundColor Cyan
        $makeCmd = @("make", "-j$Jobs") + $Targets
        Invoke-InBuilder -SdkPath $AiSdkDir -ContainerCmd $makeCmd
        Write-Host "==> Verifying produced ELF binaries:" -ForegroundColor Green
        Invoke-InBuilder -SdkPath $AiSdkDir -ContainerCmd @(
            "bash", "-c",
            'for b in face_recog_app enroll_faces capture_person add_person probe_models traffic_admin; do [ -f $b ] && file $b; done'
        )
    }
    "clean" {
        Write-Host "==> Running make clean..." -ForegroundColor Cyan
        Invoke-InBuilder -SdkPath $AiSdkDir -ContainerCmd @("make", "clean")
    }
    "verify" {
        Write-Host "==> Inspecting ARM64 binaries (file + ldd + max GLIBC):" -ForegroundColor Cyan
        Invoke-InBuilder -SdkPath $AiSdkDir -ContainerCmd @(
            "bash", "-c",
            'for b in face_recog_app enroll_faces capture_person add_person probe_models traffic_admin; do if [ -f $b ]; then echo --- $b ---; file $b; readelf -V $b | grep -oE GLIBC_[0-9.]+ | sort -Vu | tail -n 1 | sed s/^/max_glibc=/; ldd $b | grep -E not.found\|VIPhal\|NBGlinker\|opencv_core\|sqlite3\|libc\.so; fi; done'
        )
    }
    "test" {
        Write-Host "==> Running unit tests inside ARM64 container..." -ForegroundColor Cyan
        $resolvedSdk = (Resolve-Path $AiSdkDir).Path
        # Mirror shell scripts into /tmp/ws_lf with LF endings so Windows CRLF
        # checkouts run cleanly inside Linux without modifying workspace files.
        $testScript = @'
set -euo pipefail
rm -rf /tmp/ws_lf
mkdir -p /tmp/ws_lf/tests
for f in /workspace/*; do
    b="$(basename "$f")"
    [ "$b" = "tests" ] && continue
    [ "$b" = "env.sh" ] && continue
    ln -s "$f" "/tmp/ws_lf/$b"
done
tr -d '\r' < /workspace/env.sh > /tmp/ws_lf/env.sh
for f in /workspace/tests/*; do
    b="$(basename "$f")"
    case "$b" in
        *.sh) tr -d '\r' < "$f" > "/tmp/ws_lf/tests/$b"; chmod +x "/tmp/ws_lf/tests/$b" ;;
        *)    ln -s "$f" "/tmp/ws_lf/tests/$b" ;;
    esac
done
cd /tmp/ws_lf
bash tests/run_tests.sh
'@ -replace "`r`n", "`n"
        $testScript | & docker run --rm -i `
            --platform linux/arm64 `
            -v "${RepoRoot}:/workspace" `
            -v "${resolvedSdk}:/home/orangepi/ai-sdk:ro" `
            -w /workspace `
            $ImageTag bash -c 'tr -d ''\015'' | bash -s'
        if ($LASTEXITCODE -ne 0) {
            throw "Unit tests failed (exit code $LASTEXITCODE)."
        }
    }
    "shell" {
        Invoke-InBuilder -SdkPath $AiSdkDir -ContainerCmd @("bash") -Interactive
    }
}
