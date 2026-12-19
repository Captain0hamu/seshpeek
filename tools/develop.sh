#!/bin/sh
# Thin dirty-working-tree runner. The strict verify-source.py is deliberately separate.
set -eu
die() { echo "develop: $*" >&2; exit 1; }
source= mode=test sanitize=OFF selector=
while [ "$#" -gt 0 ]; do
    case $1 in
        --source|--mode|--sanitize|--test)
            [ "$#" -ge 2 ] || die "$1 requires a value"
            case $1 in --source) source=$2 ;; --mode) mode=$2 ;; --sanitize) sanitize=$2 ;; --test) selector=$2 ;; esac
            shift 2 ;;
        --) shift; break ;;
        *) die "unknown option: $1" ;;
    esac
done
[ -n "$source" ] && [ -d "$source" ] || die '--source must name an application directory'
source=$(CDPATH= cd -P -- "$source" && pwd)
verification=$(CDPATH= cd -P -- "$(dirname -- "$0")/.." && pwd)
[ "$source" != "$verification" ] || die 'source and verification must be separate roots'
[ -f "$source/CMakeLists.txt" ] || die 'source has no CMakeLists.txt'
case $sanitize in ON|OFF) ;; *) die '--sanitize must be ON or OFF' ;; esac
python=${BSESS_TEST_PYTHON:-python3}
command -v "$python" >/dev/null 2>&1 || die 'Python 3 is required for tests/demo; try ./dev test --nix'
export SESHPEEK_SOURCE_DIR="$source" PYTHONDONTWRITEBYTECODE=1
PYTHONPATH=$verification${PYTHONPATH:+:$PYTHONPATH}
export PYTHONPATH
case $mode in
    demo)
        [ -f "$verification/tools/demo.py" ] || die 'this verification checkout has no tools/demo.py'
        exec "$python" "$verification/tools/demo.py" "$@" ;;
    test) [ "$#" -eq 0 ] || die 'unexpected test arguments' ;;
    *) die 'mode must be test or demo' ;;
esac
for tool in cmake ctest; do
    command -v "$tool" >/dev/null 2>&1 || die "$tool is required; try ./dev test --nix"
done
environment=host
[ -z "${IN_NIX_SHELL:-}" ] || environment=nix
variant=normal
[ "$sanitize" = OFF ] || variant=sanitize
build=$source/build-dev/$environment/$variant
for directory in "$source/build-dev" "$source/build-dev/$environment" "$build" "$build/generated"; do
    [ ! -L "$directory" ] || die "build directory must not be a symlink: $directory"
done
mkdir -p "$build/generated"
build=$(CDPATH= cd -P -- "$build" && pwd)
case $build/ in "$source/build-dev/"*) ;; *) die 'build directory escapes build-dev' ;; esac
export SESHPEEK_INSTALLER="$build/generated/install.sh"
echo 'develop: UNVERIFIED dirty-working-tree check (not CI/release evidence)' >&2
# The release generator intentionally rejects output inside the source tree.
# Stage outside it, then copy the artifact into this development-only build.
temporary_base=${TMPDIR:-/tmp}
if [ -z "${TMPDIR:-}" ] && [ -d /tmp/opencode ]; then temporary_base=/tmp/opencode; fi
temporary=$(mktemp -d "$temporary_base/seshpeek-develop.XXXXXXXX")
trap 'rm -f "$temporary/install.sh"; rmdir "$temporary"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
"$python" "$verification/tools/build-release.py" --source-dir "$source" --generate --output-file "$temporary/install.sh"
cp "$temporary/install.sh" "$SESHPEEK_INSTALLER"
chmod +x "$SESHPEEK_INSTALLER"
rm -f "$temporary/install.sh"
rmdir "$temporary"
trap - EXIT INT TERM
if ! cmake -S "$source" -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=ON \
    "-DBSESS_SANITIZE=$sanitize" "-DBSESS_VERIFICATION_DIR=$verification" \
    "-DPython3_EXECUTABLE=$(command -v "$python")"; then
    die 'CMake configure failed; install host build dependencies or try ./dev test --nix'
fi
cmake --build "$build" --parallel
if [ -n "$selector" ]; then
    set -- -R "$selector"
else
    set --
fi
if ctest --test-dir "$build" --parallel "${BSESS_TEST_JOBS:-4}" --output-on-failure --no-tests=error "$@"; then
    echo 'develop: local checks passed; no clean-input or release provenance claim.' >&2
else
    status=$?
    echo 'develop: tests failed; missing GI/cryptography/shell dependencies? Try ./dev test --nix.' >&2
    exit "$status"
fi
