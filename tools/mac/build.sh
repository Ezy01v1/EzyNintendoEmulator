#!/bin/bash
# Builds ezyemu on a Mac: tools/mac/build.sh [release|debug] [targets...]
# Apple's compiler lacks parts of C++20 on older systems, so the first run downloads one
# (clang 20, CMake and Ninja, from conda-forge) into build/mac-toolchain. Nothing is installed
# outside build/. It needs Apple's Command Line Tools: xcode-select --install
set -euo pipefail
cd "$(dirname "$0")/../.."

config=${1:-release}
[ $# -gt 0 ] && shift
[ $# -gt 0 ] || set -- ezyemu

tools=$PWD/build/mac-toolchain
if [ ! -f "$tools/ready" ]; then
    case $(uname -m) in
        arm64) platform=osx-arm64 ;;
        *) platform=osx-64 ;;
    esac
    mkdir -p "$tools"
    echo "Downloading the compiler (once)..."
    curl -fsSL "https://micro.mamba.pm/api/micromamba/$platform/latest" | tar xj -C "$tools" bin/micromamba
    MAMBA_ROOT_PREFIX=$tools/root "$tools/bin/micromamba" create -y -q -p "$tools/env" -c conda-forge \
        clang=20 clangxx=20 libcxx-devel=20 llvm-tools=20 'cmake>=3.25,<4' ninja
    touch "$tools/ready"
fi

export PATH=$tools/env/bin:$PATH
SDKROOT=$(xcrun --show-sdk-path)
export SDKROOT
[ -f build/mac/build.ninja ] || cmake --preset mac
cmake --build --preset "mac-$config" --target "$@"
