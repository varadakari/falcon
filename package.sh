#!/usr/bin/env bash
# ==============================================================================
# package.sh — Builds a standalone, self-contained tarball of the Falcon &
# NVMe Storm v2.0 Stress Suite that can be extracted and run on any Linux server.
#
# Usage:
#   ./package.sh                            # Builds falcon_nvme_stress_suite.tar.gz
#   ./package.sh --scp bryck@192.168.6.209  # Builds & copies package to remote host
# ==============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

PKG_NAME="falcon_nvme_stress_suite"
ARCH="$(uname -m)"
DIST_DIR="${ROOT_DIR}/dist"
STAGE_DIR="${DIST_DIR}/${PKG_NAME}"
TAR_ARCH="${DIST_DIR}/${PKG_NAME}_linux_${ARCH}.tar.gz"
TAR_LATEST="${ROOT_DIR}/${PKG_NAME}.tar.gz"

echo "[1/4] Compiling C engine binaries and shared library..."
make all

echo "[2/4] Staging standalone bundle in ${STAGE_DIR}..."
rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}/logs"

cp -r bin lib include src python configs docs tests Makefile README.md run_harness.py collect_tsecond_debug.sh "${STAGE_DIR}/"
chmod +x "${STAGE_DIR}/run_harness.py" "${STAGE_DIR}/collect_tsecond_debug.sh" "${STAGE_DIR}/bin/falcon" "${STAGE_DIR}/bin/nvme_storm"

# Clean any Python bytecode caches or temporary files from staging directory
find "${STAGE_DIR}" -name "__pycache__" -type d -exec rm -rf {} +
find "${STAGE_DIR}" -name "*.pyc" -delete

echo "[3/4] Creating compressed tarball..."
tar -czf "${TAR_ARCH}" -C "${DIST_DIR}" "${PKG_NAME}"
cp "${TAR_ARCH}" "${TAR_LATEST}"

echo "[4/4] Package ready:"
ls -lh "${TAR_LATEST}" "${TAR_ARCH}"

if [[ "${1:-}" == "--scp" && -n "${2:-}" ]]; then
    REMOTE_TARGET="$2"
    REMOTE_PATH="${3:-~/}"
    echo "Uploading ${TAR_LATEST} to ${REMOTE_TARGET}:${REMOTE_PATH} ..."
    scp "${TAR_LATEST}" "${REMOTE_TARGET}:${REMOTE_PATH}"
    echo "Uploaded successfully!"
fi

cat <<EOF
================================================================================
Standalone Package Generated:
  ${TAR_LATEST}

To extract and run on your target machine (e.g., 192.168.6.209):
  tar -xzf ${PKG_NAME}.tar.gz
  cd ${PKG_NAME}
  sudo ./run_harness.py -c configs/falcon_merlin_xr7620.yaml --io-mode cdb -t 300 --reset-interval 30
================================================================================
EOF
