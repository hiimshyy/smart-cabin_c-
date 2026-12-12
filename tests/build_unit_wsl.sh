#!/usr/bin/env bash
# Build and run the C++ unit tests on a PC / WSL (Ubuntu 24.04), without a board, without the NPU
# SDK and without root. It builds the tests that exist in THIS worktree (privacy/retention tests on
# the face branch, occupancy/snapshot tests on the occupancy branch) and prints one line per test.
#
#   cd <worktree>                          # e.g. /mnt/c/bot_worktrees/smart-cabin_c-/qa7-face
#   bash tests/build_unit_wsl.sh setup     # once: fetch OpenCV headers + runtime libs (no sudo)
#   bash tests/build_unit_wsl.sh run       # build + run every test that exists here
#   bash tests/build_unit_wsl.sh all       # setup (skipped when already done) + run
#   bash tests/build_unit_wsl.sh run test_privacy_worker test_animal_snapshot_writer
#
# Exit code 0 only when every selected test built and reported "0 failed" / PASS.
#
# What is real and what is not (so a green run is not over-read):
#   * OpenCV headers, libopencv_core and libopencv_imgproc: the REAL Ubuntu 24.04 packages
#     (4.6.0), downloaded with `apt-get download` and unpacked with `dpkg -x` into $OCV_DIR
#     (default ~/occv). Nothing is installed system-wide, no sudo.
#   * libopencv_imgcodecs: NOT real. Its codec dependencies (GDCM, HDF5, TIFF ...) cannot be
#     unpacked without root, so tests/wsl_stubs/cv_imgcodecs_stub.cpp provides imwrite / imread /
#     imencode that write and read binary PPM. Tests can inspect the pixels of a saved "snapshot",
#     but JPEG encoding itself is NOT exercised.
#   * yolo_post.cpp / the NPU SDK: replaced by tests/wsl_stubs/coco_stub.cpp and
#     tests/wsl_stubs/sdk/awnn_lib.h (declarations only).
#   * sqlite3 comes from the system (libsqlite3-dev); python3 is needed for test_traffic_admin.sh.
#
# Environment: OCV_DIR (default ~/occv), BUILD_DIR (default /tmp/scabin_unit_build),
#              CXX (default g++), COMMIT=<hash> to print the commit under test (git in WSL cannot
#              read a worktree made by Windows git). Per-test logs: $BUILD_DIR/logs/<test>.log.

set -u
ROOT="$(pwd)"
if [ ! -f "$ROOT/src/main.cpp" ] || [ ! -d "$ROOT/tests" ]; then
    echo "run this from the repository (worktree) root: cd <worktree> && bash tests/build_unit_wsl.sh ..." >&2
    exit 2
fi
OCV_DIR="${OCV_DIR:-$HOME/occv}"
BUILD_DIR="${BUILD_DIR:-/tmp/scabin_unit_build}"
CXX="${CXX:-g++}"
LIBDIR="$OCV_DIR/usr/lib/x86_64-linux-gnu"
INCDIR="$OCV_DIR/usr/include/opencv4"
STUBS="$ROOT/tests/wsl_stubs"

# ---- setup: OpenCV headers and runtime libraries, no root -------------------------------------
# Header packages (libopencv-*-dev) and the two runtime libraries the tests link against, plus the
# libraries those need and that Ubuntu does not always have installed (BLAS/LAPACK, gfortran).
HEADER_PKGS="libopencv-core-dev libopencv-dev libopencv-highgui-dev libopencv-imgcodecs-dev libopencv-imgproc-dev libopencv-videoio-dev"
RUNTIME_PKGS="libopencv-core406t64 libopencv-imgproc406t64 libtbb12 liblapack3 libblas3 libgfortran5 libquadmath0"

ld_path() {
    echo "$LIBDIR:$LIBDIR/lapack:$LIBDIR/blas"
}

opencv_ready() {
    [ -f "$INCDIR/opencv2/core.hpp" ] && [ -f "$LIBDIR/libopencv_core.so.4.6.0" ] &&
        [ -f "$LIBDIR/libopencv_imgproc.so.4.6.0" ] &&
        ! LD_LIBRARY_PATH="$(ld_path)" ldd "$LIBDIR/libopencv_core.so.4.6.0" "$LIBDIR/libopencv_imgproc.so.4.6.0" 2>/dev/null | grep -q 'not found'
}

do_setup() {
    if opencv_ready; then
        echo "setup: OpenCV already in $OCV_DIR (headers + core + imgproc resolve)"
        return 0
    fi
    echo "setup: fetching OpenCV packages into $OCV_DIR (apt-get download, no sudo)"
    mkdir -p "$OCV_DIR/debs"
    ( cd "$OCV_DIR/debs" &&
      for pkg in $HEADER_PKGS $RUNTIME_PKGS; do
          ls "${pkg}"_*.deb >/dev/null 2>&1 || apt-get download "$pkg" >/dev/null 2>&1 ||
              echo "setup: could not download $pkg (is the apt index current? try: sudo apt-get update)" >&2
      done ) || true
    for deb in "$OCV_DIR"/debs/*.deb; do
        [ -f "$deb" ] && dpkg -x "$deb" "$OCV_DIR"
    done
    if opencv_ready; then
        echo "setup: OpenCV ready"
        return 0
    fi
    echo "setup: OpenCV is still incomplete. Missing shared libraries:" >&2
    LD_LIBRARY_PATH="$(ld_path)" ldd "$LIBDIR/libopencv_core.so.4.6.0" "$LIBDIR/libopencv_imgproc.so.4.6.0" 2>&1 |
        grep 'not found' | sort -u >&2
    echo "setup: download the Ubuntu package that provides each one into $OCV_DIR/debs (apt-get download <pkg>)" >&2
    echo "       and run setup again; or use a machine where libopencv-dev is installed (pkg-config opencv4)." >&2
    return 1
}

# ---- helpers ----------------------------------------------------------------------------------
mkdir -p "$BUILD_DIR/logs" "$BUILD_DIR/lf"
FAILED=0
RESULTS=()

lf_copy() { # CRLF -> LF copy of a data/script file (worktrees on /mnt/c are often CRLF)
    local out="$BUILD_DIR/lf/$(echo "$1" | tr '/' '_')"
    sed 's/\r$//' "$ROOT/$1" > "$out"
    echo "$out"
}

CXXFLAGS="-std=c++17 -Wall -Wextra -Wno-unused-parameter -I$ROOT/src -I$INCDIR -I$STUBS/sdk"
# -rpath-link: the linker must find the libraries libopencv_core itself needs (TBB, BLAS, LAPACK).
LDFLAGS="-L$LIBDIR -Wl,-rpath-link,$LIBDIR:$LIBDIR/lapack:$LIBDIR/blas -l:libopencv_core.so.4.6.0 -l:libopencv_imgproc.so.4.6.0 -lsqlite3 -lpthread"

# build_run NAME "ARGS" source...   (sources relative to the repo root; first one is the test)
build_run() {
    local name="$1" args="$2"; shift 2
    if [ "${#SELECT[@]}" -gt 0 ]; then
        local hit=0 s
        for s in "${SELECT[@]}"; do [ "$s" = "$name" ] && hit=1; done
        [ "$hit" = 1 ] || return 0
    fi
    local test_src="$1"
    if [ ! -f "$ROOT/$test_src" ]; then
        [ "${#SELECT[@]}" -gt 0 ] && { RESULTS+=("$name|NOT IN THIS BRANCH"); }
        return 0
    fi
    local log="$BUILD_DIR/logs/$name.log" bin="$BUILD_DIR/$name"
    rm -f "$bin"
    local srcs=() f
    for f in "$@"; do
        case "$f" in
            *\?) # optional source: only when this branch has it (e.g. privacy_purge.cpp)
                f="${f%\?}"
                [ -f "$ROOT/$f" ] && srcs+=("$ROOT/$f") ;;
            tests/wsl_stubs/*) srcs+=("$STUBS/${f#tests/wsl_stubs/}") ;;
            *) srcs+=("$ROOT/$f") ;;
        esac
    done
    if ! $CXX $CXXFLAGS "${srcs[@]}" $LDFLAGS -o "$bin" > "$log" 2>&1; then
        RESULTS+=("$name|BUILD FAILED (see $log)")
        FAILED=$((FAILED + 1))
        return 0
    fi
    # shellcheck disable=SC2086
    LD_LIBRARY_PATH="$(ld_path)" "$bin" $args >> "$log" 2>&1
    local rc=$?
    local line
    line="$(grep -E '^\[test_[a-z_0-9]+\] [0-9]+ checks, [0-9]+ failed' "$log" | tail -1)"
    if [ "$rc" -eq 0 ] && [ -n "$line" ] && echo "$line" | grep -q ' 0 failed'; then
        RESULTS+=("$name|PASS  $line")
    else
        RESULTS+=("$name|FAIL (exit $rc) ${line:-no result line}  see $log")
        FAILED=$((FAILED + 1))
    fi
}

run_cli_admin() { # tests/test_traffic_admin.sh drives the traffic_admin binary
    local name=test_traffic_admin
    if [ "${#SELECT[@]}" -gt 0 ]; then
        local hit=0 s
        for s in "${SELECT[@]}"; do [ "$s" = "$name" ] && hit=1; done
        [ "$hit" = 1 ] || return 0
    fi
    [ -f "$ROOT/tests/test_traffic_admin.sh" ] && [ -f "$ROOT/src/privacy_purge.cpp" ] || return 0
    local log="$BUILD_DIR/logs/$name.log" bin="$BUILD_DIR/traffic_admin"
    rm -f "$bin"
    if ! $CXX $CXXFLAGS "$ROOT"/src/traffic_admin.cpp "$ROOT"/src/traffic_db.cpp "$ROOT"/src/trip_assembler.cpp \
        "$ROOT"/src/elevator_state.cpp "$ROOT"/src/elevator_registers.cpp "$ROOT"/src/call_tracker.cpp \
        "$ROOT"/src/floor_call_coordinator.cpp "$ROOT"/src/edge_json.cpp "$ROOT"/src/resident_db.cpp \
        "$ROOT"/src/match_engine.cpp "$ROOT"/src/privacy_purge.cpp "$ROOT"/src/retention_config.cpp \
        "$ROOT"/src/log/logger.cpp $LDFLAGS -o "$bin" > "$log" 2>&1; then
        RESULTS+=("$name|BUILD FAILED (see $log)")
        FAILED=$((FAILED + 1))
        return 0
    fi
    local script
    script="$(lf_copy tests/test_traffic_admin.sh)"
    if (cd "$ROOT" && LD_LIBRARY_PATH="$(ld_path)" bash "$script" "$bin" >> "$log" 2>&1) &&
        grep -q 'PASS' "$log"; then
        RESULTS+=("$name|PASS  $(grep PASS "$log" | tail -1)")
    else
        RESULTS+=("$name|FAIL see $log")
        FAILED=$((FAILED + 1))
    fi
}

do_run() {
    command -v "$CXX" >/dev/null 2>&1 || { echo "no C++ compiler ($CXX); sudo apt-get install g++" >&2; return 2; }
    echo '#include <sqlite3.h>' | $CXX -x c++ -fsyntax-only - 2>/dev/null ||
        { echo "sqlite3.h not found; sudo apt-get install libsqlite3-dev" >&2; return 2; }
    opencv_ready || { echo "OpenCV is not set up: run 'bash tests/build_unit_wsl.sh setup' first" >&2; return 2; }

    local TS RS
    TS="$(lf_copy db/traffic_schema.sql)"
    RS="$(lf_copy db/schema.sql)"
    local LOGGER=src/log/logger.cpp
    local TRIP="src/trip_assembler.cpp src/elevator_state.cpp src/elevator_registers.cpp src/edge_json.cpp src/call_tracker.cpp src/floor_call_coordinator.cpp"
    local OCC="src/occupancy_counter.cpp"
    local IMGSTUB=tests/wsl_stubs/cv_imgcodecs_stub.cpp

    # ---- face / privacy branch -----------------------------------------------------------------
    build_run test_privacy_purge "$TS $RS" tests/test_privacy_purge.cpp src/privacy_purge.cpp $LOGGER
    build_run test_retention_config "config/retention.json" tests/test_retention_config.cpp src/retention_config.cpp
    build_run test_privacy_worker "$RS" tests/test_privacy_worker.cpp src/privacy_worker.cpp src/privacy_purge.cpp $TRIP $LOGGER
    build_run test_traffic_log_writer "$TS" tests/test_traffic_log_writer.cpp src/traffic_log_writer.cpp "src/privacy_purge.cpp?" \
        src/visitor_gallery.cpp src/traffic_db.cpp src/resident_db.cpp src/match_engine.cpp $TRIP $LOGGER $IMGSTUB
    build_run test_traffic_db "$TS $RS" tests/test_traffic_db.cpp src/traffic_db.cpp src/resident_db.cpp src/resident_enroll.cpp \
        src/match_engine.cpp $TRIP $LOGGER $IMGSTUB
    build_run test_trip_assembler "" tests/test_trip_assembler.cpp $TRIP $LOGGER
    run_cli_admin

    # ---- occupancy / SOS-1 branch --------------------------------------------------------------
    build_run test_animal_snapshot_writer "" tests/test_animal_snapshot_writer.cpp src/animal_snapshot_writer.cpp \
        tests/wsl_stubs/coco_stub.cpp $LOGGER $IMGSTUB
    build_run test_sos1_config "config/sos1_pet_alone.json" tests/test_sos1_config.cpp src/sos1_config.cpp
    build_run test_occupancy_state "" tests/test_occupancy_state.cpp src/occupancy_state.cpp $LOGGER
    build_run test_occupancy_counter "" tests/test_occupancy_counter.cpp $OCC $LOGGER
    build_run test_occupancy_guard "" tests/test_occupancy_guard.cpp src/occupancy_guard.cpp $OCC $LOGGER
    build_run test_pet_alone_rule "" tests/test_pet_alone_rule.cpp src/pet_alone_rule.cpp src/occupancy_guard.cpp $OCC $LOGGER
    build_run test_system_metrics "" tests/test_system_metrics.cpp src/system_metrics.cpp $LOGGER

    # ---- SOS-2 fall detection ------------------------------------------------------------------
    build_run test_fall_config "config/fall_detection.json config/fall_detection_replay.json" \
        tests/test_fall_config.cpp src/fall_config.cpp
    build_run test_fall_detector "" tests/test_fall_detector.cpp src/fall_detector.cpp \
        src/fall_config.cpp $LOGGER
    build_run test_cabin_signal "" tests/test_cabin_signal.cpp src/cabin_signal.cpp \
        src/fall_detector.cpp src/fall_config.cpp src/elevator_registers.cpp src/edge_json.cpp \
        $LOGGER

    # ---- both ----------------------------------------------------------------------------------
    build_run test_app_config "" tests/test_app_config.cpp src/app_config.cpp
    build_run test_door_inference "" tests/test_door_inference.cpp src/door_inference.cpp

    echo
    # A worktree created by Windows git has a .git file that points to C:/..., which git inside WSL
    # cannot follow: then pass the hash yourself (COMMIT=<hash>) or read it with git on Windows.
    local commit="${COMMIT:-$(git -c safe.directory="*" -C "$ROOT" rev-parse --short HEAD 2>/dev/null)}"
    echo "== results (commit: ${commit:-unknown, pass COMMIT=<hash>}) =="
    local r
    for r in "${RESULTS[@]}"; do printf '%-28s %s\n' "${r%%|*}" "${r#*|}"; done
    echo "== $FAILED failed or not built =="
    [ "$FAILED" -eq 0 ]
}

CMD="${1:-all}"
[ "$#" -gt 0 ] && shift
SELECT=("$@")
case "$CMD" in
    setup) do_setup ;;
    run)   do_run ;;
    all)   do_setup && do_run ;;
    *)     echo "usage: bash tests/build_unit_wsl.sh [setup|run|all] [test_name ...]" >&2; exit 2 ;;
esac
