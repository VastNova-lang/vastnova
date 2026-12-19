#!/bin/bash
set -e

if [ -z "${LLVM_CONFIG:-}" ]; then
    if command -v llvm-config-18 >/dev/null 2>&1; then
        LLVM_CONFIG=llvm-config-18
    else
        LLVM_CONFIG=llvm-config
    fi
fi

if ! command -v "$LLVM_CONFIG" >/dev/null 2>&1; then
    echo "Error: LLVM 18 is required, but '$LLVM_CONFIG' was not found." >&2
    exit 1
fi

LLVM_VERSION=$("$LLVM_CONFIG" --version)
case "$LLVM_VERSION" in
    18.*) ;;
    *)
        echo "Error: LLVM 18 is required, but '$LLVM_CONFIG' reports $LLVM_VERSION." >&2
        exit 1
        ;;
esac

echo "Building VastNova with LLVM $LLVM_VERSION..."

g++ -std=c++17 src/main.cpp src/CodeGen.cpp -I include \
    $("$LLVM_CONFIG" --cxxflags --ldflags --libs core native) \
    -fexceptions -o vastnova

echo "Build successful!"
