#!/bin/sh
# Native, Nix-free synthetic gate; no browser accounts, host configuration or emulators.
set -eu
umask 077

if [ "${1:-}" = --inside ] || [ "${1:-}" = --preflight ]; then
    mkdir -p /work/tmp /work/home
    export TMPDIR=/work/tmp HOME=/work/home
    cd /application
    export SESHPEEK_SOURCE_DIR=/application PYTHONPATH="/verification${PYTHONPATH:+:$PYTHONPATH}"
    executable=$(python3 -c 'import json; print(json.load(open("/application/release.json"))["name"])')
    # Validate the tools actually selected by PATH, not merely installed packages.
    # In particular BusyBox grep lacks the byte offsets used by PATH marker edits.
    for tool in grep stat dd readlink find sed cmp ps; do
        location=$(command -v "$tool") || {
            echo "Synthetic gate requires $tool on PATH with GNU-compatible features" >&2
            exit 1
        }
        version=$("$tool" --version 2>&1) || :
        printf '%s=%s\n%s\n' "$tool" "$location" "$version" >> /logs/tool-versions.txt
    done
    # Test-only dependency: inspect numeric child ownership without process arguments.
    # BusyBox ps exists on Alpine but does not support the TUI test's exact options.
    if ! ps -axo pid=,ppid= > /work/ps-probe.txt || [ ! -s /work/ps-probe.txt ]; then
        echo 'TUI tests require ps with numeric -axo pid=,ppid= output (procps)' >&2
        exit 1
    fi
    # Exercise the exact grep options needed by the installer using only synthetic text.
    printf 'before\nsynthetic-marker\nafter\n' > /work/grep-probe.txt
    [ "$(LC_ALL=C grep -a -F -x -b -- synthetic-marker /work/grep-probe.txt)" = '7:synthetic-marker' ] || {
        echo 'grep requires GNU-compatible -a -F -x -b byte-offset features' >&2
        exit 1
    }
    # Match the installer's redirected byte copies, including an EOF suffix that
    # must not truncate bytes already written (also exercised with uutils dd).
    printf '0123456789' > /work/dd-input.txt
    printf '0123789' > /work/dd-expected.txt
    if ! {
        dd if=/work/dd-input.txt bs=65536 count=4 iflag=count_bytes conv=notrunc status=none > /work/dd-output.txt &&
        dd if=/work/dd-input.txt bs=65536 skip=7 iflag=skip_bytes conv=notrunc status=none >> /work/dd-output.txt &&
        dd if=/work/dd-input.txt bs=65536 skip=10 iflag=skip_bytes conv=notrunc status=none >> /work/dd-output.txt &&
        cmp -s /work/dd-expected.txt /work/dd-output.txt
    }; then
        echo 'dd requires GNU-compatible byte counts/skips and nontruncating EOF copies' >&2
        exit 1
    fi
    if [ "${1:-}" = --preflight ]; then
        echo 'Synthetic tool capability preflight PASS'
        exit 0
    fi
    {
        cat /etc/os-release
        uname -sm
        cc --version
        cmake --version
        python3 --version
        command -v grep
        grep --version || :
        flock --version || :
        pkg-config --modversion sqlite3 liblz4 jansson libcurl openssl gio-2.0
    } > /logs/versions.txt 2>&1
    (ldd --version || :) > /logs/libc.txt 2>&1
    if command -v dpkg-query >/dev/null; then
        dpkg-query -W > /logs/packages.txt
    elif command -v rpm >/dev/null; then
        rpm -qa | sort > /logs/packages.txt
    else
        apk info -v > /logs/packages.txt
    fi
    cat > /work/curl-probe.c <<'EOF'
#include <curl/curl.h>
#include <stdio.h>
int main(void) {
    const curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    printf("libcurl=%s\n", v->version);
    return v->version == NULL;
}
EOF
    cc /work/curl-probe.c $(pkg-config --cflags --libs libcurl) -o /work/curl-probe
    /work/curl-probe > /logs/curl.txt
    cat /logs/curl.txt
    run_logged() {
        label=$1
        shift
        if "$@" > "/logs/$label.log" 2>&1; then
            echo "$label PASS" | tee -a /logs/status.txt
        else
            status=$?
            echo "$label FAIL exit=$status" | tee -a /logs/status.txt
            tail -n 60 "/logs/$label.log"
            return "$status"
        fi
    }
    run_logged configure cmake -S . -B /work/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=ON -DBSESS_VERIFICATION_DIR=/verification
    run_logged build cmake --build /work/build -j "${BSESS_TEST_JOBS:-4}"
    run_logged ctest ctest --test-dir /work/build --output-on-failure \
        --parallel "${BSESS_TEST_JOBS:-4}" -LE host-tool
    tail -n 5 /logs/ctest.log
    run_logged installer-smoke python3 /verification/tests/test_installer.py \
        InstallerTests.test_install_update_rollback_uninstall \
        InstallerTests.test_real_bash_startup_path_and_single_quote_prefix \
        InstallerTests.test_real_zsh_startup_path_and_single_quote_prefix \
        InstallerTests.test_real_fish_startup_path_and_single_quote_prefix \
        InstallerTests.test_empty_suffix_dd_append_never_truncates_user_prefix
    if [ -f /etc/fedora-release ]; then
        {
            command -v firefox
            firefox --version
            command -v geckodriver
            geckodriver --version
        } > /logs/browser-versions.txt 2>&1
        run_logged firefox python3 /verification/tests/smoke_live.py "/work/build/$executable" --browser firefox
    fi
    exit 0
fi

case "${1:-}" in
    ubuntu|fedora|alpine) distro=$1 ;;
    *) echo "Usage: sh tools/test-distros.sh ubuntu|fedora|alpine [--source PATH]" >&2; exit 2 ;;
esac
repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
shift
source=${SESHPEEK_SOURCE_DIR:-}
if [ "${1:-}" = --source ] && [ "$#" = 2 ]; then source=$2; elif [ "$#" != 0 ]; then exit 2; fi
[ -n "$source" ] || { echo 'Set SESHPEEK_SOURCE_DIR or --source PATH' >&2; exit 2; }
source=$(CDPATH= cd -- "$source" && pwd)
base=${TMPDIR:-/tmp/opencode}
mkdir -p "$base"
work=$(mktemp -d "$base/distro-$distro.XXXXXX")
mkdir "$work/context" "$work/logs"
. "$repo/tools/stage-snapshots.sh"
stage_snapshots
cp "$work/provenance.txt" "$work/application-sha256.txt" "$work/verification-sha256.txt" "$work/logs/"
echo "Gate logs: $work/logs"
cp "$work/verification/tools/$distro.Dockerfile" "$work/context/Dockerfile"
if [ "$distro" = fedora ]; then
    # Fedora has Firefox RPMs but no geckodriver RPM. These official release asset
    # API digests pin integrity, not signature/authenticity. Never emulate a CPU.
    case "$(uname -m)" in
        x86_64)
            driver_arch=linux64
            driver_sha=e815130ea95983e162ae91843b48d3a3ce991735635fce83a647afde21e09f7e
            driver_machine=3e00 ;;
        aarch64|arm64)
            driver_arch=linux-aarch64
            driver_sha=8fd90b951422fbad5b56539fb344dff66eb3f986d615d8d6fde9f1f62dad610c
            driver_machine=b700 ;;
        *) echo 'Fedora browser gate requires native x86_64 or aarch64' >&2; exit 1 ;;
    esac
    driver_url="https://github.com/mozilla/geckodriver/releases/download/v0.37.1/geckodriver-v0.37.1-$driver_arch.tar.gz"
    printf 'external_dependency=geckodriver\nversion=0.37.1\nurl=%s\nsha256=%s\n' \
        "$driver_url" "$driver_sha" > "$work/logs/geckodriver-source.txt"
    curl --proto '=https' --proto-redir '=https' --tlsv1.2 -fsSL --retry 2 \
        "$driver_url" -o "$work/geckodriver.tar.gz"
    printf '%s  %s\n' "$driver_sha" "$work/geckodriver.tar.gz" | sha256sum -c -
    # Extract only the named member to stdout: archive paths never become paths.
    tar -xzOf "$work/geckodriver.tar.gz" geckodriver > "$work/context/geckodriver"
    driver_elf=$(od -An -tx1 -N6 "$work/context/geckodriver" | tr -d ' \n')
    driver_actual_machine=$(od -An -tx1 -j18 -N2 "$work/context/geckodriver" | tr -d ' \n')
    if [ "$driver_elf" != 7f454c460201 ] || [ "$driver_actual_machine" != "$driver_machine" ]; then
        echo 'geckodriver ELF architecture does not match native host' >&2
        exit 1
    fi
    printf 'elf_class=ELF64\nelf_endian=little\nelf_machine=%s\n' \
        "$driver_actual_machine" >> "$work/logs/geckodriver-source.txt"
    chmod 755 "$work/context/geckodriver"
fi
# Container executes as the calling user; the private enclosing directory stays 0700.
image="seshpeek-$distro-gate:$(basename "$work")"
docker build --build-arg "RUNNER_UID=$(id -u)" -t "$image" "$work/context" > "$work/logs/image-build.log" 2>&1
docker image inspect "$image" > "$work/logs/image.json"
docker run --rm --user "$(id -u):$(id -g)" \
    --mount "type=bind,src=$work/application,dst=/application,readonly" \
    --mount "type=bind,src=$work/verification,dst=/verification,readonly" \
    --mount "type=bind,src=$work/logs,dst=/logs" \
    "$image" sh /verification/tools/test-distros.sh --inside
