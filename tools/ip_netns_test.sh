#!/bin/bash
# IP over OPAL between two dongles plugged into the same computer. Each opald runs in its own network
# namespace, so the kernel cannot short-cut the traffic between the two interfaces: every packet crosses
# the radio. Unprivileged user namespaces give each opald CAP_NET_ADMIN inside its namespace only, so no
# root is needed (kernel.unprivileged_userns_clone must allow it). From the repository root:
#
#   tools/ip_netns_test.sh PORT_A PORT_B OUT_DIR
#
# Writes raw outputs (ping, iperf3 JSON, file transfer, opald logs and counters) to OUT_DIR.
set -u
A=$1; B=$2; OUT=$3
mkdir -p "$OUT"
OPALD=${OPALD:-tools/opald/target/release/opald}
RUN=$(mktemp -d)
# what was measured, with what
{
  echo "{"
  echo "  \"date\": \"$(date -Iseconds)\","
  echo "  \"git\": \"$(git describe --always --dirty)\","
  echo "  \"git_diff_sha256\": \"$(git diff HEAD | sha256sum | cut -c1-16)\","
  echo "  \"kernel\": \"$(uname -sr)\","
  echo "  \"cpu\": \"$(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //')\","
  echo "  \"rustc\": \"$(rustc --version)\","
  echo "  \"iperf3\": \"$(iperf3 --version | head -1)\","
  echo "  \"ncat\": \"$(ncat --version 2>&1 | head -1)\","
  echo "  \"ping\": \"$(ping -V | head -1)\","
  echo "  \"board_A\": $(/usr/bin/python3 -I tools/opal_hci.py info "$A"),"
  echo "  \"board_B\": $(/usr/bin/python3 -I tools/opal_hci.py info "$B")"
  echo "}"
} > "$OUT/meta.json"
unshare -rn sleep infinity & HA=$!
unshare -rn sleep infinity & HB=$!
sleep 0.3
NA="nsenter --preserve-credentials -t $HA -U -n"; NB="nsenter --preserve-credentials -t $HB -U -n"
cleanup() {
    kill $PA $PB $HA $HB 2>/dev/null; wait 2>/dev/null
    rm -rf "$RUN"
}
trap cleanup EXIT
$NA ip link set lo up; $NB ip link set lo up
mkdir -p $RUN/A $RUN/B
$NA "$OPALD" "$A" --ifname opalA --run-dir $RUN/A > "$OUT/opald_A.log" 2>&1 & PA=$!
$NB "$OPALD" "$B" --ifname opalB --run-dir $RUN/B > "$OUT/opald_B.log" 2>&1 & PB=$!
t0=$(date +%s.%N)
for i in $(seq 200); do
    grep -q "^fd4f" $RUN/A/opalA.hosts 2>/dev/null && grep -q "^fd4f" $RUN/B/opalB.hosts 2>/dev/null && break
    sleep 0.1
done
echo "neighbour_resolved_s $(echo "$(date +%s.%N) - $t0" | bc)" > "$OUT/summary.txt"
B6=$(grep -o 'addresses [0-9a-f:]*' "$OUT/opald_B.log" | head -1 | cut -d' ' -f2)
B4=$(grep -o ', 10\.[0-9.]*' "$OUT/opald_B.log" | head -1 | cut -c3-)
A6=$(grep -o 'addresses [0-9a-f:]*' "$OUT/opald_A.log" | head -1 | cut -d' ' -f2)
echo "A $A6 / B $B6 $B4" >> "$OUT/summary.txt"
if [ -z "$B6" ] || [ -z "$A6" ] || ! kill -0 $PA $PB 2>/dev/null; then
    echo "opald did not come up:"; cat "$OUT"/opald_*.log; exit 1
fi
cp $RUN/A/opalA.hosts "$OUT/hosts_A.txt"
$NA ip -br addr > "$OUT/ip_addr_A.txt"; $NA ip link show opalA >> "$OUT/ip_addr_A.txt"
# latency: 100 pings at 5/s, small and full-MTU (1440 - 40 IPv6 - 8 ICMP = 1392 bytes of payload)
$NA ping -6 -c 100 -i 0.2 -s 56   $B6 > "$OUT/ping6_56.txt"
$NA ping -6 -c 100 -i 0.2 -s 1392 $B6 > "$OUT/ping6_1392.txt"
$NA ping -4 -c 100 -i 0.2 -s 56   $B4 > "$OUT/ping4_56.txt"
$NA ping -4 -c 100 -i 0.2 -s 1412 -M do $B4 > "$OUT/ping4_1412.txt"
$NA ping -6 -c 20 -i 0.2 -I opalA fe80::$(echo $B6 | cut -d: -f5-) > "$OUT/ping6_linklocal.txt"
# a packet over the MTU is refused locally, not fragmented on the air
$NA ping -6 -c 3 -i 0.2 -s 1400 $B6 > "$OUT/ping6_over_mtu.txt" 2>&1
# throughput: TCP, 3 runs of 15 s each way, IPv6
$NB iperf3 -s > "$RUN/iperf_server.log" 2>&1 & IP=$!
sleep 0.5
for r in 1 2 3; do
    $NA iperf3 -6 -c $B6 -t 15 --get-server-output -J > "$OUT/iperf_tcp_AtoB_run$r.json"
    $NA iperf3 -6 -c $B6 -t 15 -R --get-server-output -J > "$OUT/iperf_tcp_BtoA_run$r.json"
done
$NA iperf3 -4 -c $B4 -t 15 --get-server-output -J > "$OUT/iperf_tcp4_AtoB.json"
kill $IP 2>/dev/null
# a file over plain TCP with netcat, checked end to end
head -c 1048576 /dev/urandom > $RUN/file.bin
$NB sh -c "ncat -6 -l 5000 > $RUN/file.rcv" & NCP=$!
sleep 0.5
ts=$(date +%s.%N)
timeout 120 $NA sh -c "ncat -6 --send-only $B6 5000 < $RUN/file.bin"
wait $NCP
te=$(date +%s.%N)
echo "nc_1MiB_s $(echo "$te - $ts" | bc) sha_match $([ "$(sha256sum < $RUN/file.bin)" = "$(sha256sum < $RUN/file.rcv)" ] && echo yes || echo no)" >> "$OUT/summary.txt"
sleep 11
cp $RUN/A/opalA.stats "$OUT/stats_A.txt" 2>/dev/null; cp $RUN/B/opalB.stats "$OUT/stats_B.txt" 2>/dev/null
echo "done: $OUT"
cat "$OUT/summary.txt"
