#!/bin/sh
# Stop OMCI/PON test and turn the laser off.
DIR=/root/t60g-omci
"$DIR/gn28wr" 6 0x6e 0x40 >/dev/null 2>&1
rmmod omci1 2>/dev/null
rmmod zx279131_pon 2>/dev/null
echo "stopped: laser off, omci1/zx279131_pon unloaded"