#!/bin/sh
# T60G (ZX279131, Linux 7.3.7) standalone PON + OMCI helper
# Usage: /root/t60g-omci/start.sh [SN] [LOID] [ONU_ID]
# Defaults are placeholders; pass your own SN / LOID (or use the UCI/LuCI flow).
# ONU_ID is parsed from the driver status (OLT-assigned "onu-id N"), fallback 215.
# NOTE: omci1's txgem must equal the OLT-assigned ONU-ID, otherwise upstream GEM data is dropped.

DIR=/root/t60g-omci
STATUS=/sys/kernel/debug/zx279131-pon/status
SN="${1:-ZTEG00000000}"
LOID="${2:-0000000000000000}"
ONU_ID="${3:-}"

chmod +x "$DIR/gn28wr" 2>/dev/null

rmmod omci1 2>/dev/null
rmmod zx279131_pon 2>/dev/null
sleep 1

# Make sure the GN28L95 laser is off before re-inserting the driver.
"$DIR/gn28wr" 6 0x6e 0x40 >/dev/null 2>&1

MOD=/lib/modules/7.3.7/zx279131-pon.ko
[ -f "$MOD" ] || MOD="$DIR/zx279131-pon.new44.ko"

echo "loading $MOD (sn=$SN regid=$LOID)"
insmod "$MOD" sn="$SN" regid="$LOID" || exit 1
sleep 2

N0=$(sed -n 's/.*sn_req=\([0-9][0-9]*\).*/\1/p' "$STATUS" 2>/dev/null | head -1)
echo "sn_req=$N0; waiting for a new Serial_Number request"
i=0
while [ $i -lt 30 ]; do
  sleep 1
  N1=$(sed -n 's/.*sn_req=\([0-9][0-9]*\).*/\1/p' "$STATUS" 2>/dev/null | head -1)
  [ "$N1" != "$N0" ] && break
  i=$((i+1))
done
echo "sn_req $N0 -> $N1 after ${i}s"
sleep 3

echo "opening laser"
"$DIR/gn28wr" 6 0x6e 0x02 || { echo "gn28wr open failed"; exit 1; }

KEY=""
i=0
while [ $i -lt 40 ]; do
  sleep 1
  ST=$(grep '^state' "$STATUS" 2>/dev/null | head -1)
  KEY=$(grep '^omci key' "$STATUS" 2>/dev/null | head -1 | sed 's/.*: *//')
  echo "t+$((i+1)) $ST key=$KEY"
  case "$ST" in
    *O5*)
      case "$KEY" in
        ""|00000000000000000000000000000000) ;;
        *) break ;;
      esac
      ;;
  esac
  i=$((i+1))
done

case "$KEY" in
  ""|00000000000000000000000000000000)
    echo "no valid O5/omci key after timeout; turning laser off"
    "$DIR/gn28wr" 6 0x6e 0x40 >/dev/null 2>&1
    exit 1
    ;;
esac

if [ -z "$ONU_ID" ]; then
  ONU_ID=$(sed -n 's/.*onu-id[[:space:]]*\([0-9][0-9]*\).*/\1/p' "$STATUS" 2>/dev/null | head -1)
fi
ONU_ID="${ONU_ID:-215}"
echo "ONU-ID/txgem=$ONU_ID"

insmod "$DIR/omci1.ko" omcikey="$KEY" mode=10 txgem="$ONU_ID" forcekick=1 poll_ms=50
RC=$?
echo "omci1 insmod rc=$RC key=$KEY txgem=$ONU_ID"
if [ $RC -ne 0 ]; then
  "$DIR/gn28wr" 6 0x6e 0x40 >/dev/null 2>&1
fi
exit $RC
