#!/bin/bash
# test_zap.sh - PX-S3U Rapid Channel Zapping & Stress Test Script
#
# Continuously switches between Terrestrial (GR) and Satellite (BS) channels
# to verify hardware stability, USB interface recovery, and lock consistency.

set -e

CHANNELS=("27" "BS15" "21" "BS01" "25" "BS03" "28" "BS13")
TOTAL_ROUNDS=${1:-20} # Default 20 switches (or pass number as $1)
DURATION_PER_CH=3     # 3 seconds per channel

echo "=========================================================="
echo " PX-S3U Rapid Channel Zapping Stress Test"
echo " Total switches: ${TOTAL_ROUNDS}"
echo " Duration per channel: ${DURATION_PER_CH} sec"
echo " Channels pool: ${CHANNELS[*]}"
echo "=========================================================="

SUCCESS_COUNT=0
FAIL_COUNT=0
START_ALL=$(date +%s)

for i in $(seq 1 "${TOTAL_ROUNDS}"); do
    # Pick channel in round-robin fashion
    CH_INDEX=$(( (i - 1) % ${#CHANNELS[@]} ))
    TARGET_CH="${CHANNELS[${CH_INDEX}]}"

    echo ""
    echo "----------------------------------------------------------"
    echo "[Round ${i}/${TOTAL_ROUNDS}] Switching to channel: ${TARGET_CH} ..."
    echo "----------------------------------------------------------"

    ROUND_START=$(date +%s%N)
    
    # Run recpx to /dev/null
    if ./tools/recpx/recpx "${TARGET_CH}" "${DURATION_PER_CH}" - > /dev/null; then
        ROUND_END=$(date +%s%N)
        DIFF_MS=$(( (ROUND_END - ROUND_START) / 1000000 ))
        echo "[+] Round ${i} SUCCESS (${TARGET_CH}, total time: ${DIFF_MS} ms)"
        SUCCESS_COUNT=$((SUCCESS_COUNT + 1))
    else
        echo "[-] Round ${i} FAILED on channel ${TARGET_CH}!"
        FAIL_COUNT=$((FAIL_COUNT + 1))
    fi

    # Small 200ms pause between channel switches to simulate fast user zapping
    sleep 0.2
done

END_ALL=$(date +%s)
TOTAL_ELAPSED=$((END_ALL - START_ALL))

echo ""
echo "=========================================================="
echo " Stress Test Completed in ${TOTAL_ELAPSED} seconds!"
echo " Total Rounds: ${TOTAL_ROUNDS}"
echo " Success: ${SUCCESS_COUNT}"
echo " Failed:  ${FAIL_COUNT}"
echo "=========================================================="

if [ "${FAIL_COUNT}" -eq 0 ]; then
    echo "🎉 ALL CHANNEL SWITCHES PASSED WITH ZERO ERRORS!"
    exit 0
else
    echo "⚠️ SOME CHANNEL SWITCHES FAILED!"
    exit 1
fi
