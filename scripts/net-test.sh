#!/bin/sh
# End-to-end network test: one boot exercises DHCP, ping, DNS-using HTTP,
# the Linux socket ABI and the inbound HTTP server.
#
#   guest -> host    http://10.0.2.2:18099/hello.txt   (host python server)
#   guest -> host    ping 10.0.2.2
#   host  -> guest   http://127.0.0.1:18080/          (hostfwd to guest :8080)
#
# Needs qemu-system-x86_64 from scripts/qemu.sh and python3 on the host.
set -e
cd "$(dirname "$0")/.."

# Default is the Intel 82540EM model; `test-net-rtl` sets NIC_DEVICE=rtl8139
# so the same end-to-end checks run on the second backend.
NIC_DEVICE=${NIC_DEVICE:-e1000}

make >/dev/null

for port in 18099 18080; do
    if ! python3 - "$port" <<'PY'
import socket, sys
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1])))
s.close()
PY
    then
        echo "network test: port $port is already in use; stop the old listener" >&2
        exit 1
    fi
done

HOSTROOT=$(mktemp -d)
printf 'hello from the host\n' > "$HOSTROOT/hello.txt"
python3 -m http.server 18099 --bind 127.0.0.1 --directory "$HOSTROOT" \
    >/tmp/spiral-net-host.log 2>&1 &
HPID=$!
LOG=$(mktemp /tmp/spiral-net-guest.XXXXXX.log)
BODY=$(mktemp /tmp/spiral-net-body.XXXXXX)

cleanup() {
    kill "$HPID" 2>/dev/null || true
    rm -rf "$HOSTROOT" "$BODY"
}
trap cleanup EXIT INT TERM

# Boot, then run the guest commands on a schedule that leaves time for each
# blocking operation (DHCP, TCP handshakes).
{
    sleep 4;  printf 'ip\r'
    sleep 2;  printf 'socktest\r'
    sleep 4;  printf 'http get http://10.0.2.2:18099/hello.txt\r'
    sleep 4;  printf 'ping 10.0.2.2 2\r'
    sleep 5;  printf 'http serve 8080\r'
    sleep 3;  printf 'http get http://127.0.0.1:8080/\r'
    sleep 2;  printf 'ipv6 status\r'
    sleep 2;  printf 'ipv6 ping fe80::2 1\r'
    sleep 3;  printf 'ipv6 ping fec0::2 1\r'
    sleep 2;  printf 'ipv6 status\r'
    sleep 5;  printf 'poweroff\r'
} | timeout 70 scripts/qemu.sh -kernel build/spiral.elf -display none -serial stdio \
        -no-reboot -m 256M \
        -netdev user,id=n0,hostfwd=tcp:127.0.0.1:18080-:8080 \
        -device "$NIC_DEVICE,netdev=n0" > "$LOG" 2>&1 &
QPID=$!

# The guest starts its server about 19 s after launch.
sleep 23
STATUS=$(curl -sS -m 6 -o "$BODY" -w '%{http_code}' http://127.0.0.1:18080/ || echo 000)
sleep 2
TRAV=$(curl --path-as-is -sS -m 8 -o /dev/null -w '%{http_code}' \
       'http://127.0.0.1:18080/%2e%2e/welcome.txt' || echo 000)
wait "$QPID" || true

CLEAN=$(sed 's/\x1b\[[0-9;]*m//g' "$LOG" | tr -d '\r')
FAIL=0

check() {
    if printf '%s' "$CLEAN" | grep -q "$1"; then
        printf '  ok    %s\n' "$2"
    else
        printf '  FAIL  %s\n' "$2"
        FAIL=1
    fi
}

printf 'network test\n'
check 'address  10\.0\.2\.15' 'DHCP bound 10.0.2.15'
check 'HTTP 200' 'outbound HTTP got a 200'
check 'hello from the host' 'outbound HTTP body arrived'
check 'socktest: ok' 'Linux socket ABI (socket/connect/send/recv)'
check 'bytes from 10\.0\.2\.2' 'ICMP ping reply'
check 'http: serving /home/user/www on port 8080' 'inbound HTTP server listening'
check 'Spiral OS is serving this page' 'loopback HTTP got the page'
check 'global fec0:' 'IPv6 SLAAC global address'
check 'router fe80::2' 'IPv6 RA router'
check 'bytes from fe80::2' 'IPv6 link-local ping'
check 'bytes from fec0::2' 'IPv6 global ping'
check 'ra [1-9]' 'IPv6 router advertisement received'

if [ "$STATUS" = 200 ] && grep -q 'Spiral OS is serving this page' "$BODY"; then
    printf '  ok    host fetched the guest web server (HTTP %s)\n' "$STATUS"
else
    printf '  FAIL  host fetched the guest web server (HTTP %s)\n' "$STATUS"
    FAIL=1
fi

if [ "$TRAV" = 403 ]; then
    printf '  ok    encoded path traversal is refused (HTTP %s)\n' "$TRAV"
else
    printf '  FAIL  encoded path traversal is refused (HTTP %s)\n' "$TRAV"
    FAIL=1
fi

if [ "$FAIL" -ne 0 ]; then
    printf '\nguest log: %s\n' "$LOG"
    exit 1
fi
rm -f "$LOG"
printf 'network test passed\n'
