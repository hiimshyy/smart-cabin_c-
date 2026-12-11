#!/usr/bin/env bash
# Build and test smart-cabin_c- for Orange Pi 4 Pro (ARM64 / Debian 12) via Docker.
# Usage:
#   ./scripts/docker_build.sh build [make-targets...]   # default: all
#   ./scripts/docker_build.sh test
#   ./scripts/docker_build.sh clean
#   ./scripts/docker_build.sh verify
#   ./scripts/docker_build.sh image
#   ./scripts/docker_build.sh shell
#
# Env overrides:
#   SMART_CABIN_AI_SDK   Path to Allwinner ai-sdk (default: $HOME/Downloads/ai-sdk)
#   SMART_CABIN_IMAGE    Docker image tag (default: smart-cabin-builder:bookworm-arm64)
#   SMART_CABIN_JOBS     Parallel jobs (default: nproc)
#   INSTALL_LINT_TOOLS   Set to 1 when building image to include clang-format/clang-tidy

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ACTION="${1:-build}"
shift || true

AI_SDK_DIR="${SMART_CABIN_AI_SDK:-$HOME/Downloads/ai-sdk}"
IMAGE_TAG="${SMART_CABIN_IMAGE:-smart-cabin-builder:bookworm-arm64}"
JOBS="${SMART_CABIN_JOBS:-0}"
INSTALL_LINT_TOOLS="${INSTALL_LINT_TOOLS:-0}"

build_image() {
    echo "==> Building Docker image ${IMAGE_TAG} (linux/arm64)..."
    docker build --platform linux/arm64 \
        --build-arg "INSTALL_LINT_TOOLS=${INSTALL_LINT_TOOLS}" \
        -f "${REPO_ROOT}/docker/Dockerfile.arm64" \
        -t "${IMAGE_TAG}" \
        "${REPO_ROOT}/docker"
}

ensure_image() {
    if ! docker image inspect "${IMAGE_TAG}" >/dev/null 2>&1; then
        build_image
    fi
}

check_sdk() {
    local req=(
        "examples/libawnn_viplite/awnn_lib.c"
        "examples/libawnn_viplite/awnn_quantize.c"
        "viplite-tina/lib/aarch64-none-linux-gnu/v2.0/inc/vip_lite.h"
        "viplite-tina/lib/aarch64-none-linux-gnu/v2.0/inc/vip_lite_common.h"
        "viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libVIPhal.so"
        "viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libNBGlinker.so"
    )
    for rel in "${req[@]}"; do
        if [ ! -f "${AI_SDK_DIR}/${rel}" ]; then
            echo "ERROR: Missing SDK file: ${AI_SDK_DIR}/${rel}" >&2
            echo "Set SMART_CABIN_AI_SDK=/path/to/ai-sdk" >&2
            exit 1
        fi
    done
}

run_in_builder() {
    docker run --rm --platform linux/arm64 \
        -v "${REPO_ROOT}:/workspace" \
        -v "${AI_SDK_DIR}:/home/orangepi/ai-sdk:ro" \
        -w /workspace \
        "${IMAGE_TAG}" "$@"
}

ensure_arm64_binfmt() {
    local arch
    arch="$(docker info --format '{{.Architecture}}' 2>/dev/null || true)"
    if [ "${arch}" = "aarch64" ] || [ "${arch}" = "arm64" ]; then
        return 0
    fi
    if ! docker run --privileged --rm tonistiigi/binfmt 2>/dev/null | grep -q 'qemu-aarch64'; then
        echo "==> Registering QEMU arm64 binfmt emulator..."
        docker run --privileged --rm tonistiigi/binfmt --install arm64 >/dev/null
    fi
}

resolve_safe_jobs() {
    if [ "${JOBS}" -gt 0 ] 2>/dev/null; then
        return 0
    fi
    local cpus mem_bytes mem_mb by_ram cap
    cpus="$(docker info --format '{{.NCPU}}' 2>/dev/null || echo 2)"
    mem_bytes="$(docker info --format '{{.MemTotal}}' 2>/dev/null || echo 2147483648)"
    mem_mb=$(( mem_bytes / 1048576 ))
    by_ram=$(( mem_mb / 700 ))
    [ "${by_ram}" -lt 1 ] && by_ram=1
    [ "${cpus}" -lt 1 ] && cpus=1
    cap="${by_ram}"
    [ "${cpus}" -lt "${cap}" ] && cap="${cpus}"
    [ "${cap}" -gt 6 ] && cap=6
    JOBS="${cap}"
}

case "${ACTION}" in
    image)
        ensure_arm64_binfmt
        build_image
        ;;
    build)
        check_sdk
        ensure_arm64_binfmt
        ensure_image
        resolve_safe_jobs
        if [ $# -eq 0 ]; then
            set -- all
        fi
        echo "==> Compiling ARM64 target(s): $* (-j${JOBS})"
        run_in_builder make -j"${JOBS}" "$@"
        run_in_builder bash -c 'for b in face_recog_app enroll_faces capture_person add_person probe_models traffic_admin; do [ -f "$b" ] && file "$b"; done'
        ;;
    clean)
        check_sdk
        ensure_arm64_binfmt
        ensure_image
        run_in_builder make clean
        ;;
    verify)
        check_sdk
        ensure_arm64_binfmt
        ensure_image
        run_in_builder bash -c 'for b in face_recog_app enroll_faces capture_person add_person probe_models traffic_admin; do if [ -f "$b" ]; then echo "--- $b ---"; file "$b"; ldd "$b" | grep -E "not found|VIPhal|NBGlinker|opencv_core|sqlite3|libc\.so"; fi; done'
        ;;
    test)
        check_sdk
        ensure_arm64_binfmt
        ensure_image
        run_in_builder bash tests/run_tests.sh
        ;;
    shell)
        check_sdk
        ensure_arm64_binfmt
        ensure_image
        docker run --rm -it --platform linux/arm64 \
            -v "${REPO_ROOT}:/workspace" \
            -v "${AI_SDK_DIR}:/home/orangepi/ai-sdk:ro" \
            -w /workspace \
            "${IMAGE_TAG}" bash
        ;;
    *)
        echo "Usage: $0 {build [targets...]|test|clean|verify|image|shell}" >&2
        exit 1
        ;;
esac
