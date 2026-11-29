#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="${ROOT_DIR}/build"
BIN_DIR="${ROOT_DIR}/bin"
BUILD_TYPE="${BUILD_TYPE:-Release}"

if [[ "${1:-}" == "clean" ]]; then
    echo "Cleaning build and bin directories..."
    rm -rf "${BUILD_DIR}" "${BIN_DIR:?}"/*
    exit 0
fi

mkdir -p "${BUILD_DIR}" "${BIN_DIR}"

echo "[1/2] Configuring CMake (${BUILD_TYPE})..."
cmake -S "${ROOT_DIR}" -B "${BUILD_DIR}" \
    -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
    -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="${BIN_DIR}"

echo "[2/2] Building project and unit tests..."
cmake --build "${BUILD_DIR}" -j"$(nproc)"

echo "Binaries generated in ${BIN_DIR}:"
echo "  - ${BIN_DIR}/http2_client"
echo "  - ${BIN_DIR}/http2_unit_tests"

if [[ "${1:-}" == "test" ]]; then
    echo "Running unit tests..."
    "${BIN_DIR}/http2_unit_tests"
fi
