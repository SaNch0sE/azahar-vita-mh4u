#!/usr/bin/env bash
# Builds one release vpk for the PS Vita, the way .github/workflows/vita-release.yml does.
#
# Runs inside the vitasdk image the workflow pins (Ubuntu 24.04, VITASDK=/usr/local/vitasdk), as
# root. The image has cmake, ninja, python3 and git but not clang: the build compiles with clang 21
# (docs/building.md: 22 miscompiles NEON for 32-bit ARM), so this adds it from apt.llvm.org.
#
# Usage: tools/ci/vita-release.sh TITLEID "APP NAME" OUT.vpk
# The same thing locally, from the source tree, with the image digest from the workflow
# (--security-opt label=disable lets an SELinux host's container read the mounted tree; a git
# worktree also needs its main repository mounted at the same path):
#   podman run --rm --security-opt label=disable -v "$PWD:$PWD" -w "$PWD" \
#       docker.io/vitasdk/vitasdk@sha256:<digest> \
#       tools/ci/vita-release.sh AZAHMH4UB "Azahar MH4U" build-ci-out/Azahar-MH4U.vpk

set -euo pipefail

if [[ $# -ne 3 ]]; then
    echo "Usage: $0 TITLEID \"APP NAME\" OUT.vpk" >&2
    exit 1
fi
titleid=$1
app_name=$2
out=$3

if ! command -v clang-21 >/dev/null; then
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -q
    apt-get install -y -q --no-install-recommends ca-certificates curl
    install -d /etc/apt/keyrings
    curl -fsSL https://apt.llvm.org/llvm-snapshot.gpg.key -o /etc/apt/keyrings/apt.llvm.org.asc
    . /etc/os-release
    echo "deb [signed-by=/etc/apt/keyrings/apt.llvm.org.asc] http://apt.llvm.org/${VERSION_CODENAME}/ llvm-toolchain-${VERSION_CODENAME}-21 main" \
        > /etc/apt/sources.list.d/llvm-21.list
    apt-get update -q
    # clang-tools-21 has clang-scan-deps-21, which CMake looks for with C++20.
    apt-get install -y -q --no-install-recommends clang-21 clang-tools-21 lld-21 llvm-21
fi
clang-21 --version | head -1

: "${VITASDK:=/usr/local/vitasdk}"
export VITASDK
head -1 "$VITASDK/version_info.txt" || true

build=build-ci-$titleid
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE=CMakeModules/toolchain-vita-clang.cmake \
    -DAZAHAR_VITA_TITLEID="$titleid" -DAZAHAR_VITA_APP_NAME="$app_name"
ninja -C "$build" src/citra_vita/citra_vita.vpk-vpk

mkdir -p "$(dirname "$out")"
cp "$build/src/citra_vita/citra_vita.vpk" "$out"
ls -l "$out"
