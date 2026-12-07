#!/usr/bin/env bash
# ==============================================================================
# collect_tsecond_debug.sh
#
# Automatically discovers all NVMe namespaces whose model starts with "Tsecond"
# (excluding Dell BOSS-N1 or other non-Tsecond drives), runs `Tsecond_FAE_Tool`
# (`gc-status` and `analyze`) on each drive, collects all generated `<SN>.vda`
# debug dumps and SMART/analyze logs, and packages everything into a timestamped
# `.tar.gz` and `.zip` archive.
#
# Usage:
#   sudo ./collect_tsecond_debug.sh
#   sudo ./collect_tsecond_debug.sh --fae-dir /home/bryck/Tsecond_Linux_FAE_Tool --out-dir /home/bryck/tsecond_debug_bundles
# ==============================================================================
set -euo pipefail

FAE_DIR="${FAE_DIR:-/home/bryck/Tsecond_Linux_FAE_Tool}"
OUT_BASE="${OUT_BASE:-$(pwd)/tsecond_debug_bundles}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --fae-dir)
            FAE_DIR="$2"
            shift 2
            ;;
        --out-dir)
            OUT_BASE="$2"
            shift 2
            ;;
        -h|--help)
            echo "Usage: sudo $0 [--fae-dir /path/to/Tsecond_Linux_FAE_Tool] [--out-dir /path/to/output]"
            exit 0
            ;;
        *)
            echo "Unknown option: $1"
            exit 1
            ;;
    esac
done

FAE_BIN="${FAE_DIR}/Tsecond_FAE_Tool"
if [[ ! -x "${FAE_BIN}" ]]; then
    echo "[ERROR] Tsecond_FAE_Tool binary not found or not executable at: ${FAE_BIN}" >&2
    exit 1
fi

if [[ "${EUID}" -ne 0 ]]; then
    echo "[INFO] Elevating privileges with sudo..."
    exec sudo -E bash "$0" --fae-dir "${FAE_DIR}" --out-dir "${OUT_BASE}"
fi

STAMP="$(date +%Y%m%d_%H%M%S)"
HOST="$(hostname -s 2>/dev/null || echo host)"
BUNDLE_NAME="tsecond_vda_debug_${HOST}_${STAMP}"
STAGE_DIR="${OUT_BASE}/${BUNDLE_NAME}"
VDA_OUT_DIR="${STAGE_DIR}/vda_files"
LOG_OUT_DIR="${STAGE_DIR}/drive_logs"
SUMMARY_FILE="${STAGE_DIR}/summary.txt"

mkdir -p "${VDA_OUT_DIR}" "${LOG_OUT_DIR}"

echo "================================================================================" | tee "${SUMMARY_FILE}"
echo " Tsecond NVMe FAE Debug & VDA Collection — $(date '+%Y-%m-%d %H:%M:%S %Z')"      | tee -a "${SUMMARY_FILE}"
echo " Host:     ${HOST}"                                                               | tee -a "${SUMMARY_FILE}"
echo " FAE Tool: ${FAE_BIN}"                                                            | tee -a "${SUMMARY_FILE}"
echo " Staging:  ${STAGE_DIR}"                                                          | tee -a "${SUMMARY_FILE}"
echo "================================================================================" | tee -a "${SUMMARY_FILE}"

# Save `nvme list` output if nvme-cli is installed
if command -v nvme >/dev/null 2>&1; then
    nvme list > "${STAGE_DIR}/nvme_list.txt" 2>&1 || true
fi
dmesg -T | tail -n 1000 > "${STAGE_DIR}/dmesg_tail.txt" 2>&1 || true

# Discover all primary NVMe block namespaces (/dev/nvme<N>n1, skipping multipath aliases nvmeXcYn1)
# whose model starts with "Tsecond"
declare -a TSECOND_DEVS=()
declare -a TSECOND_SNS=()
declare -a TSECOND_MODELS=()
declare -a TSECOND_FWS=()

for blk_path in $(ls -d /sys/class/block/nvme*n1 2>/dev/null | sort -V); do
    base="$(basename "${blk_path}")"
    # Skip multipath internal block nodes like nvme1c1n1, nvme2c2n1, nvme14c14n1
    if [[ "${base}" =~ ^nvme[0-9]+c[0-9]+n[0-9]+$ ]]; then
        continue
    fi
    dev_node="/dev/${base}"
    [[ -b "${dev_node}" ]] || continue

    model="$(cat "${blk_path}/device/model" 2>/dev/null | xargs || true)"
    sn="$(cat "${blk_path}/device/serial" 2>/dev/null | xargs || true)"
    fw="$(cat "${blk_path}/device/firmware_rev" 2>/dev/null | xargs || true)"

    if [[ "${model}" == Tsecond* ]]; then
        TSECOND_DEVS+=("${dev_node}")
        TSECOND_SNS+=("${sn}")
        TSECOND_MODELS+=("${model}")
        TSECOND_FWS+=("${fw}")
    else
        echo "[SKIP] ${dev_node} (SN=${sn}, Model='${model}' — does not start with Tsecond)" | tee -a "${SUMMARY_FILE}"
    fi
done

TOTAL_DRIVES="${#TSECOND_DEVS[@]}"
echo "--------------------------------------------------------------------------------" | tee -a "${SUMMARY_FILE}"
echo " Discovered ${TOTAL_DRIVES} Tsecond NVMe drive(s) for VDA collection"             | tee -a "${SUMMARY_FILE}"
echo "--------------------------------------------------------------------------------" | tee -a "${SUMMARY_FILE}"

if [[ "${TOTAL_DRIVES}" -eq 0 ]]; then
    echo "[ERROR] No drives starting with 'Tsecond' found!" >&2
    exit 1
fi

printf "%-14s %-18s %-10s %-30s %-12s %s\n" "DEVICE" "SERIAL_NUMBER" "FW_REV" "MODEL" "GC_STATUS" "VDA_FILE" | tee -a "${SUMMARY_FILE}"
echo "--------------------------------------------------------------------------------" | tee -a "${SUMMARY_FILE}"

# Tsecond_FAE_Tool must be invoked from its own directory (or with -i) so it locates config/ and writes analyze/VDA-YYYY-MM-DD/
pushd "${FAE_DIR}" >/dev/null

COLLECTED_COUNT=0
FAILED_COUNT=0

for (( i=0; i<TOTAL_DRIVES; i++ )); do
    dev="${TSECOND_DEVS[$i]}"
    sn="${TSECOND_SNS[$i]}"
    model="${TSECOND_MODELS[$i]}"
    fw="${TSECOND_FWS[$i]}"
    dev_short="$(basename "${dev}")"
    drv_log="${LOG_OUT_DIR}/${dev_short}_${sn}_analyze.log"

    {
        echo "=================================================================="
        echo "Device:        ${dev}"
        echo "Serial Number: ${sn}"
        echo "Model:         ${model}"
        echo "Firmware Rev:  ${fw}"
        echo "Timestamp:     $(date '+%Y-%m-%d %H:%M:%S')"
        echo "=================================================================="
    } > "${drv_log}"

    # 1. Query GC status
    gc_out="$("./Tsecond_FAE_Tool" "${dev}" gc-status 2>&1 || true)"
    echo -e "\n--- gc-status ---\n${gc_out}" >> "${drv_log}"
    gc_clean="$(echo "${gc_out}" | tr -d '\r' | sed 's/\x1b\[[0-9;]*m//g' | tail -n 1 | xargs || echo "unknown")"

    # 2. Run analyze to generate <SN>.vda
    echo -e "\n--- analyze ---" >> "${drv_log}"
    if analyze_out="$("./Tsecond_FAE_Tool" "${dev}" analyze 2>&1)"; then
        echo "${analyze_out}" >> "${drv_log}"
    else
        echo "${analyze_out}" >> "${drv_log}"
        echo "[WARN] analyze returned non-zero on ${dev} (SN=${sn})" >> "${SUMMARY_FILE}"
    fi

    # Extract saved .vda path from output or locate by serial number under analyze/
    saved_vda="$(echo "${analyze_out}" | sed 's/\x1b\[[0-9;]*m//g' | grep -oE '/[^[:space:]]+\.vda' | tail -n 1 || true)"
    if [[ -z "${saved_vda}" || ! -f "${saved_vda}" ]]; then
        saved_vda="$(find "${FAE_DIR}/analyze" -type f -name "${sn}.vda" -printf '%T@ %p\n' 2>/dev/null | sort -n | tail -n 1 | cut -d' ' -f2- || true)"
    fi

    if [[ -n "${saved_vda}" && -f "${saved_vda}" ]]; then
        dest_vda="${VDA_OUT_DIR}/${dev_short}_${sn}.vda"
        cp -f "${saved_vda}" "${dest_vda}"
        # Also keep a copy named strictly <SN>.vda as Tsecond FAE expects
        cp -f "${saved_vda}" "${VDA_OUT_DIR}/${sn}.vda"
        COLLECTED_COUNT=$((COLLECTED_COUNT + 1))
        vda_status="$(basename "${dest_vda}") ($(du -h "${dest_vda}" | cut -f1))"
    else
        FAILED_COUNT=$((FAILED_COUNT + 1))
        vda_status="MISSING"
    fi

    printf "%-14s %-18s %-10s %-30s %-12s %s\n" "${dev}" "${sn}" "${fw}" "${model}" "${gc_clean}" "${vda_status}" | tee -a "${SUMMARY_FILE}"
done

# Copy FAE tool internal logs if present
if [[ -d "${FAE_DIR}/log" ]]; then
    cp -r "${FAE_DIR}/log" "${STAGE_DIR}/fae_tool_logs" 2>/dev/null || true
fi
if [[ -f "${FAE_DIR}/error.log" ]]; then
    cp -f "${FAE_DIR}/error.log" "${STAGE_DIR}/fae_error.log" 2>/dev/null || true
fi

popd >/dev/null

echo "--------------------------------------------------------------------------------" | tee -a "${SUMMARY_FILE}"
echo " VDA Collection Complete: ${COLLECTED_COUNT}/${TOTAL_DRIVES} drives succeeded (${FAILED_COUNT} failed)" | tee -a "${SUMMARY_FILE}"
echo "--------------------------------------------------------------------------------" | tee -a "${SUMMARY_FILE}"

# Create .tar.gz archive (and .zip if `zip` is available)
TAR_FILE="${OUT_BASE}/${BUNDLE_NAME}.tar.gz"
tar -czf "${TAR_FILE}" -C "${OUT_BASE}" "${BUNDLE_NAME}"

ZIP_FILE="${OUT_BASE}/${BUNDLE_NAME}.zip"
if command -v zip >/dev/null 2>&1; then
    (cd "${OUT_BASE}" && zip -rq "${ZIP_FILE}" "${BUNDLE_NAME}")
elif command -v python3 >/dev/null 2>&1; then
    python3 -c "import shutil; shutil.make_archive('${OUT_BASE}/${BUNDLE_NAME}', 'zip', '${OUT_BASE}', '${BUNDLE_NAME}')"
fi

# Adjust ownership if invoked via sudo so the regular user can scp/read without sudo
if [[ -n "${SUDO_USER:-}" ]]; then
    chown -R "${SUDO_USER}:${SUDO_USER}" "${OUT_BASE}" 2>/dev/null || true
fi

echo "================================================================================"
echo " Debug Archives Generated:"
ls -lh "${TAR_FILE}"
[[ -f "${ZIP_FILE}" ]] && ls -lh "${ZIP_FILE}"
echo "================================================================================"
