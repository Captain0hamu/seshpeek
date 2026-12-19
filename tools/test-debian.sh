#!/bin/sh
# Disposable native Debian gate. Download hashes are pins, not signature claims.
set -eu
umask 077

if [ "${1:-}" = --inside ]; then
    mkdir -p /work/source /work/tmp
    chmod 700 /work/tmp
    export TMPDIR=/work/tmp
    export SESHPEEK_SOURCE_DIR=/application PYTHONPATH="/verification${PYTHONPATH:+:$PYTHONPATH}"
    executable=$(python3 -c 'import json; print(json.load(open("/application/release.json"))["name"])')
    dpkg-query -W -f='${binary:Package}=${Version}\n' > /logs/packages.txt
    {
        uname -sm
        cc --version
        cmake --version
        firefox-esr --version
        geckodriver --version
        google-chrome-stable --version
    } > /logs/versions.txt 2>&1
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
    failed=0
    run_logged() {
        label=$1
        shift
        if "$@" > "/logs/$label.log" 2>&1; then
            echo "$label PASS" | tee -a /logs/status.txt
        else
            status=$?
            echo "$label FAIL exit=$status" | tee -a /logs/status.txt
            tail -n 50 "/logs/$label.log"
            failed=1
            return 1
        fi
    }
    for mode in release asan; do
        sanitize=OFF
        build_type=Release
        if [ "$mode" = asan ]; then sanitize=ON; build_type=Debug; fi
        build=/work/build-$mode
        if run_logged "$mode-configure" cmake -S /application -B "$build" -G Ninja \
            -DCMAKE_BUILD_TYPE="$build_type" -DBSESS_SANITIZE="$sanitize" \
            -DBUILD_TESTING=ON -DBSESS_VERIFICATION_DIR=/verification \
            && run_logged "$mode-build" cmake --build "$build" -j4; then
            {
                readelf -l "$build/$executable"
                readelf -d "$build/$executable"
                ldd "$build/$executable"
            } > "/logs/$mode-elf.txt" 2>&1
            if [ "$mode" = asan ]; then
                run_logged "$mode-ctest" ctest --test-dir "$build" --output-on-failure --parallel 4 -LE host-tool || :
            else
                run_logged "$mode-ctest" ctest --test-dir "$build" --output-on-failure --parallel 4 || :
            fi
            run_logged "$mode-firefox" python3 /verification/tests/smoke_live.py "$build/$executable" --browser firefox || :
            run_logged "$mode-chrome" python3 /verification/tests/smoke_live.py "$build/$executable" --browser chrome || :
            run_logged "$mode-keyring" python3 /verification/tests/smoke_chrome_offline.py "$build/$executable" || :
        fi
    done
    exit "$failed"
fi

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
source=${SESHPEEK_SOURCE_DIR:-}
if [ "${1:-}" = --source ] && [ "$#" = 2 ]; then source=$2; elif [ "$#" != 0 ]; then exit 2; fi
[ -n "$source" ] || { echo 'Set SESHPEEK_SOURCE_DIR or --source PATH' >&2; exit 2; }
source=$(CDPATH= cd -- "$source" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp/opencode}/bsess-debian.XXXXXX")
mkdir "$work/context" "$work/logs"
. "$repo/tools/stage-snapshots.sh"
stage_snapshots
cp "$work/provenance.txt" "$work/application-sha256.txt" "$work/verification-sha256.txt" "$work/logs/"
# The fixed UID 1000 container runner needs this bind mount writable across host
# UIDs. The enclosing host mktemp directory stays 0700 and blocks other users.
# All contents are synthetic diagnostics, never browser accounts or secrets.
chmod 777 "$work/logs"
echo "Gate logs: $work/logs"
curl -fsSL --retry 2 \
    https://github.com/mozilla/geckodriver/releases/download/v0.37.1/geckodriver-v0.37.1-linux64.tar.gz \
    -o "$work/context/geckodriver.tar.gz"
# Matches the official GitHub release asset API digest (not a verified signature).
echo "e815130ea95983e162ae91843b48d3a3ce991735635fce83a647afde21e09f7e  $work/context/geckodriver.tar.gz" | sha256sum -c -
curl -fsSL --retry 2 \
    https://dl.google.com/linux/chrome/deb/pool/main/g/google-chrome-stable/google-chrome-stable_158.0.8127.88-1_amd64.deb \
    -o "$work/context/google-chrome.deb"
# Equivalent to the project's Nix-pinned sha256-play2wCoy38ToddU9qrZH4QBSQZFLG37fz6tkwNdoDs=.
echo "a656b2db00a8cb7f13a1d754f6aad91f84014906452c6dfb7f3ead93035da03b  $work/context/google-chrome.deb" | sha256sum -c -
cp "$work/verification/tools/debian.Dockerfile" "$work/context/Dockerfile"
cp "$work/verification/tools/test-debian.sh" "$work/context/test-debian.sh"
image="bsess-debian-gate:$(basename "$work")"
if ! docker build --platform linux/amd64 -t "$image" "$work/context" > "$work/logs/image-build.log" 2>&1; then
    tail -n 60 "$work/logs/image-build.log"
    exit 1
fi
docker image inspect "$image" > "$work/logs/image.json"
# Non-root browser sandbox needs user namespaces; default Docker seccomp blocked
# unshare -Ur in this environment. This changes only this disposable container.
docker run --rm --platform linux/amd64 --shm-size=1g \
    --security-opt seccomp=unconfined \
    --mount "type=bind,src=$work/application,dst=/application,readonly" \
    --mount "type=bind,src=$work/verification,dst=/verification,readonly" \
    --mount "type=bind,src=$work/logs,dst=/logs" \
    "$image" sh /verification/tools/test-debian.sh --inside
