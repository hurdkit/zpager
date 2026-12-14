#!/usr/bin/env bash
# Boot a hurdkit guest with the out-of-tree zpager mach-defpager
# overlaid at /hurd/mach-defpager, run the pressure matrix + cycle
# canary + stats probe, then power off.  (zpager is the project name;
# zram_* identifiers, config keys, and test program names keep the
# established zram spelling.)
#
# Manual QEMU flow (proven against the hurd.packages image; the
# virtio_boot_lib shape does not match this guest: UP kernel wants
# -smp 1, IDE disk + e1000, GRUB boots from the image itself):
#   fresh qcow2 overlay -> boot stock -> stage pager+config+tests to
#   /root -> guest reboot (pager autostarts at swapon/tmpfs) ->
#   pressure matrix -> zram_probe -> serial essential-death scan.
#
# Environment:
#   BASE_IMG   staged image to back the overlay (default hurd.packages)
#   BINARY     mach-defpager binary (default build/mach-defpager)
#   RAM_MB     guest RAM (default 512)
#   SSH_PORT   forwarded SSH port (default 2026)
#   SIZE       zram_size config token (default 32M)
#   ALGO       zram_algo config token (default lz4)
#   MODE       smoke|full (default full: all modes + cycle + probe)
#   KEEP       1 = keep QEMU running at the end (default 0)
#   WORKDIR    overlay/serial dir (default /tmp/zram-test)
set -uo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
HURDKIT="${HURDKIT:-${HOME}/src/hurdkit}"
BASE_IMG="${BASE_IMG:-${HURDKIT}/img/hurd.packages.qcow2}"
BINARY="${BINARY:-${REPO_ROOT}/build/mach-defpager}"
RAM_MB="${RAM_MB:-512}"
MODE="${MODE:-full}"
SSH_PORT="${SSH_PORT:-2026}"
SSH_HOST="${SSH_HOST:-127.0.0.1}"
SSH_KEY="${SSH_KEY:-${HURDKIT}/img/keys/root_p384}"
SIZE="${SIZE:-32M}"
ALGO="${ALGO:-lz4}"
KEEP="${KEEP:-0}"
WORKDIR="${WORKDIR:-/tmp/zram-test}"
SSHOpts=(-i "$SSH_KEY" -o StrictHostKeyChecking=no
         -o UserKnownHostsFile=/dev/null -o BatchMode=yes
         -o LogLevel=ERROR -o IdentitiesOnly=yes -o ConnectTimeout=10)
FAILED=0
N=0
mkdir -p "$WORKDIR"

tap() { N=$((N+1)); echo "ok $N - $1"; }
tap_fail() { N=$((N+1)); echo "not ok $N - $1"; FAILED=1; }
ssh_guest() { ssh "${SSHOpts[@]}" -p "$SSH_PORT" root@"$SSH_HOST" "$@"; }
scp_guest() {
  scp "${SSHOpts[@]}" -P "$SSH_PORT" "$1" root@"$SSH_HOST":"$2" 2>/dev/null
}

cleanup() {
  if [[ "$KEEP" != "1" && -n "${QEMU_PID:-}" ]]; then
    kill -9 "$QEMU_PID" 2>/dev/null || true
  fi
}
trap cleanup EXIT

for f in "$BASE_IMG" "$SSH_KEY" "$BINARY"; do
  [[ -f "$f" ]] || { echo "zram-test: missing $f" >&2; exit 1; }
done

# Build the pager and every guest binary unconditionally through
# Make, whose header dependencies now cover layout and pattern changes.
export PATH="${HOME}/opt/x86_64-gnu/bin:$PATH"
make -C "$REPO_ROOT" all probe pressure cycle   CC="${HOME}/opt/x86_64-gnu/bin/x86_64-gnu-gcc"   CPATH="${HOME}/opt/x86_64-gnu/include" >/dev/null || {
  echo "zram-test: cross build failed" >&2; exit 1; }
EXPECTED_MD5="$(md5sum "$BINARY" | awk '{print $1}')"
[[ -n "$EXPECTED_MD5" ]] || { echo "zram-test: cannot hash pager" >&2; exit 1; }

# Fresh overlay (REUSE discipline: never reuse a dirty overlay).
OVERLAY="$WORKDIR/overlay.qcow2"
SERIAL="$WORKDIR/serial.log"
rm -f "$OVERLAY"
: > "$SERIAL"
qemu-img create -f qcow2 -b "$BASE_IMG" -F qcow2 "$OVERLAY" >/dev/null || {
  echo "zram-test: overlay create failed" >&2; exit 1; }

qemu-system-x86_64 -enable-kvm -cpu host -smp 1 -m "${RAM_MB}M" \
  -drive file="$OVERLAY",if=ide,cache=writeback \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22 \
  -device e1000,netdev=net0 \
  -nographic -serial file:"$SERIAL" &
QEMU_PID=$!
echo "zram-test: QEMU pid=$QEMU_PID port=$SSH_PORT size=$SIZE algo=$ALGO mode=$MODE"
sleep 3
if ! kill -0 "$QEMU_PID" 2>/dev/null; then
  echo "zram-test: QEMU exited at startup (port $SSH_PORT busy?)" >&2
  exit 1
fi

wait_ssh() {  # seconds budget
  local deadline=$((SECONDS + $1))
  while (( SECONDS < deadline )); do
    if ssh_guest 'true' 2>/dev/null; then return 0; fi
    sleep 3
  done
  return 1
}

if wait_ssh 180; then tap "stage-1 boot (stock pager)"; else
  tap_fail "stage-1 boot (stock pager)"; exit 1
fi
STAGE1_UPTIME="$(ssh_guest 'awk '\''{print $1}'\'' /proc/uptime' 2>/dev/null || true)" 

# Stage pager + config + test binaries to /root (survives guest reboot;
# /tmp does not), then reboot into the tier pager.
stage_ok=1
scp_guest "$BINARY" /root/mach-defpager.new || stage_ok=0
scp_guest "${REPO_ROOT}/build/zram_pressure" /root/zram_pressure || stage_ok=0
scp_guest "${REPO_ROOT}/build/zram_cycle" /root/zram_cycle || stage_ok=0
scp_guest "${REPO_ROOT}/build/zram_probe" /root/zram_probe || stage_ok=0
if [[ $stage_ok == 1 ]]; then
  if ssh_guest "
    set -e
    md5sum /root/mach-defpager.new | grep -q "^$EXPECTED_MD5 " || exit 1
    cp /root/mach-defpager.new /hurd/mach-defpager
    chmod 755 /hurd/mach-defpager /root/zram_pressure /root/zram_cycle /root/zram_probe
    printf 'zram_size=$SIZE\nzram_algo=$ALGO\n' > /etc/mach-defpager.conf
    sync" >/dev/null; then
    tap "stage pager+config+tests"
  else
    tap_fail "stage pager+config+tests"; exit 1
  fi
else
  tap_fail "stage pager+config+tests"; exit 1
fi

ssh_guest 'reboot' >/dev/null 2>&1 || true
sleep 5
if wait_ssh 240; then tap "tier pager boot (restarted)"; else
  tap_fail "tier pager boot (restarted)"; exit 1
fi

GUEST_MD5="$(ssh_guest 'md5sum /hurd/mach-defpager' 2>/dev/null | awk '{print $1}')"
GUEST_CONF="$(ssh_guest 'cat /etc/mach-defpager.conf' 2>/dev/null || true)"
GUEST_UPTIME="$(ssh_guest 'awk '\''{print $1}'\'' /proc/uptime' 2>/dev/null || true)"
echo "  # guest md5=$GUEST_MD5 expected=$EXPECTED_MD5 uptime=$GUEST_UPTIME (stage1 $STAGE1_UPTIME)"
echo "$GUEST_CONF" | sed 's/^/  # /'
boot_ok=1
[[ "$GUEST_MD5" == "$EXPECTED_MD5" ]] || boot_ok=0
[[ "$GUEST_CONF" == *"zram_size=$SIZE"* ]] || boot_ok=0
[[ "$GUEST_CONF" == *"zram_algo=$ALGO"* ]] || boot_ok=0
# /proc/uptime is seconds since boot: a genuine reboot yields a much
# smaller uptime than stage-1 had accumulated.  Require it when both
# samples are available (protects against a foreign/stale guest).
if [[ -n "$STAGE1_UPTIME" && -n "$GUEST_UPTIME" ]]; then
  awk -v a="$GUEST_UPTIME" -v b="$STAGE1_UPTIME" 'BEGIN{exit !(a < b)}' || boot_ok=0
fi
if [[ $boot_ok != 1 ]]; then
  tap_fail "restarted guest identity (md5/config/uptime)"; exit 1
fi
tap "restarted guest identity (md5/config/uptime)" 

run_mode() {  # name, guest-command
  local desc="$1"; shift
  local out
  out="$(ssh_guest "timeout 280 $1" 2>&1)" || true
  echo "$out" | tail -n 3 | sed 's/^/  # /'
  if echo "$out" | grep -q "PASS"; then tap "$desc"; else tap_fail "$desc"; fi
}

run_mode "pressure anon 64" '/root/zram_pressure anon 64'
run_mode "pressure zero 64" '/root/zram_pressure zero 64'
if [[ "$MODE" == "full" ]]; then
  run_mode "pressure tmpfs 64" '/root/zram_pressure tmpfs 64'
  run_mode "pressure random 64" '/root/zram_pressure random 64'
  run_mode "pressure anon 96" '/root/zram_pressure anon 96'
  run_mode "cycle canary 48MBx4" '/root/zram_cycle 48 4'
  probe_out="$(ssh_guest '/root/zram_probe' 2>&1 || true)"
  echo "$probe_out" | sed 's/^/  # /'
  if echo "$probe_out" | grep -q "probe: PASS" \
     && { [[ "$SIZE" == "0" || "$SIZE" == "0%" ]] || echo "$probe_out" | grep -q "tier_state[[:space:]]*2"; }; then
    tap "stats probe tier_state"
  else
    tap_fail "stats probe tier_state"
  fi
fi

# The essential pager must never die, and no guest task may crash:
# either occurrence is a hard fail proven repeatedly in-guest.
if grep -q "essential task mach-defpager died" "$SERIAL"; then
  tap_fail "no essential-pager death in serial log"
else
  tap "no essential-pager death in serial log"
fi
if grep -q "crashed, signal" "$SERIAL"; then
  tap_fail "no guest task crash in serial log"
else
  tap "no guest task crash in serial log"
fi

ssh_guest 'poweroff' >/dev/null 2>&1 || true

if [[ $FAILED -eq 0 ]]; then
  echo "PASS zram-test MODE=$MODE (serial: $SERIAL)"
else
  echo "FAIL zram-test MODE=$MODE (serial: $SERIAL)"
fi
exit $FAILED
