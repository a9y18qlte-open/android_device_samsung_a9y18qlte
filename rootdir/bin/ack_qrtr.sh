#!/vendor/bin/sh
# 6.18 ACK: Linux QRTR userspace in place of the QTI daemons, which do not
# work on the upstream kernel. pd-mapper serves the ADSP audio (avs/audio)
# and modem protection domains, diag-router keeps the modem watchdog fed,
# rmtfs serves modem EFS from copies of modemst1/modemst2/fsc, and
# tqftpserv serves the WLAN user PD firmware.
#
# The daemons are children of this script and the script waits for them:
# init kills a service's whole process group once its main process exits.
LD=/vendor/ack-qrtr/lib/ld-musl-aarch64.so.1
LIB=/vendor/ack-qrtr/lib
BIN=/vendor/ack-qrtr/bin

part() {
    for b in /sys/class/block/sda*; do
        grep -q "^PARTNAME=$1$" "$b/uevent" 2>/dev/null && echo "/dev/block/${b##*/}" && return
    done
}

D=/cache/rmtfs
if [ ! -f "$D/modem_fsg" ]; then
    mkdir -p "$D"
    dd if="$(part modemst1)" of="$D/modem_fs1" bs=1048576 2>/dev/null
    dd if="$(part modemst2)" of="$D/modem_fs2" bs=1048576 2>/dev/null
    dd if="$(part fsc)" of="$D/modem_fsc" bs=1048576 2>/dev/null
    dd if=/dev/zero of="$D/modem_fsg" bs=1048576 count=2 2>/dev/null
fi

"$LD" --library-path "$LIB" "$BIN/pd-mapper" > /cache/ack_pdm.log 2>&1 &
"$LD" --library-path "$LIB" "$BIN/diag-router" > /cache/ack_diag.log 2>&1 &
mkdir -p /cache/tftp
"$BIN/tqftpserv" > /cache/ack_tftp.log 2>&1 &
sleep 1
"$LD" --library-path "$LIB" "$BIN/rmtfs" -o "$D" > /cache/ack_rmtfs.log 2>&1 &
sleep 2

for r in /sys/class/remoteproc/remoteproc*; do
    [ "$(cat "$r/name" 2>/dev/null)" = "4080000.remoteproc" ] || continue
    [ "$(cat "$r/state" 2>/dev/null)" = "running" ] || echo start > "$r/state"
done

for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    [ -d /sys/class/net/wlan0 ] && break
    sleep 1
done
if [ -d /sys/class/net/wlan0 ] && [ -r /mnt/vendor/efs/wifi/.mac.info ]; then
    ip link set wlan0 address "$(cat /mnt/vendor/efs/wifi/.mac.info)" 2>/dev/null
fi

wait
