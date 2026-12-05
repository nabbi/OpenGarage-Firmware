#!/bin/sh
# Upload a firmware image to an OpenGarage unit through its update server on
# port 8080 (the Manual Firmware Update path), then wait for it to come back.
#
# Usage: tools/flash_firmware.sh [-p http_port] [-n] <host> <firmware.bin>
#   -p  web UI port, if changed from 80 (the update server is always 8080)
#   -n  check the host and device key only; do not upload
#
# The device key is read from OG_DKEY, or prompted for. It is sent both as the
# X-OG-Device-Key header (1.2.6 and later) and as the dkey form field (1.2.3 to
# 1.2.5), so one command works across versions. The unit must be in station
# mode, and 1.2.6 and later refuse uploads until a device key has been set.
set -eu

usage() { sed -n '5,7p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2; }
die() { echo "$*" >&2; exit 1; }

PORT=80 CHECK_ONLY=
while getopts p:nh o; do
	case $o in
	p) PORT=$OPTARG ;;
	n) CHECK_ONLY=1 ;;
	*) usage ;;
	esac
done
shift $((OPTIND - 1))
[ $# -eq 2 ] || usage
HOST=$1 BIN=$2
[ -f "$BIN" ] || die "$BIN: no such file"
WEB=http://$HOST:$PORT

# Waits up to $1 seconds for /jc to answer with a firmware version; prints it.
wait_fwv() {
	end=$(($(date +%s) + $1))
	while :; do
		v=$(curl -s -m 3 "$WEB/jc" 2>/dev/null | sed -n 's/.*"fwv":\([0-9]*\).*/\1/p') || true
		[ -n "$v" ] && { echo "$v"; return 0; }
		[ "$(date +%s)" -lt "$end" ] || return 1
		sleep 2
	done
}

KEY=${OG_DKEY-}
if [ -z "$KEY" ]; then
	[ -t 0 ] || die "set OG_DKEY or run from a terminal"
	printf 'Device key: ' >&2
	stty -echo; trap 'stty echo' EXIT INT TERM
	IFS= read -r KEY || true
	stty echo; trap - EXIT INT TERM; echo >&2
fi
[ -n "$KEY" ] || die "empty device key"
KEY_HEADER=hex:$(printf %s "$KEY" | od -An -tx1 | tr -d ' \n')

echo "contacting $WEB ..."
OLD=$(wait_fwv 60) || die "$WEB/jc did not answer"
echo "running firmware $OLD"

# /cc with only a key changes nothing: 2 means a wrong key, 48 a valid one.
r=$(curl -s -m 5 -G --data-urlencode "dkey=$KEY" "$WEB/cc")
case $r in
*'"result":48'*) echo "device key accepted" ;;
*'"result":2'*) die "wrong device key" ;;
*) die "unexpected reply from /cc: $r" ;;
esac
[ -z "$CHECK_ONLY" ] || exit 0

echo "uploading $BIN ($(wc -c < "$BIN") bytes) ..."
r=$(curl -s -m 180 -H "X-OG-Device-Key: $KEY_HEADER" --form-string "dkey=$KEY" \
	-F "file=@$BIN;type=application/octet-stream" "http://$HOST:8080/update") ||
	die "upload failed (curl exit $?)"
case $r in
*'"result":1,'*|*'"result":1}'*) echo "upload accepted; waiting for the restart ..." ;;
*) die "upload refused: $r" ;;
esac

sleep 15
NEW=$(wait_fwv 180) || die "$WEB/jc did not answer after the update"
echo "firmware $OLD -> $NEW"
