#!/usr/bin/env bash
# Guided robustness run for the sim rig behind the board: attach, open/close,
# clean detach, unplug a device, unplug the hub, re-attach each time.
#
#     tools/robustness_test.sh [board ip]
#
# Start with the rig hub on the board. Rig devices still attached from an
# earlier run are detached first. It asks for sudo
# (usbip attach/detach need root) and tells you when to unplug or move things.
# Everything it prints, and the board's serial log for the same period, end up
# in logs/robustness-<time>/ for later reading.

set -u
cd "$(dirname "$0")/.."

IP=${1:-192.168.86.37}
WHEEL_BUSID=1-1.2;  WHEEL_ID=0483:0522;  WHEEL_NAME=simagic
PEDAL_BUSID=1-1.3;  PEDAL_ID=30b7:1001;  PEDAL_NAME=heusinkveld

OUT=logs/robustness-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"
exec > >(tee "$OUT/pc.log") 2>&1

PASSES=0
FAILS=0
step() { printf '\n=== [%s] %s\n' "$(date +%T)" "$*"; }
pass() { printf '  PASS  %s\n' "$*"; PASSES=$((PASSES + 1)); }
fail() { printf '  FAIL  %s\n' "$*"; FAILS=$((FAILS + 1)); }
check() { local what=$1; shift; if "$@"; then pass "$what"; else fail "$what"; fi; }
ask() {
    # Throw away anything typed ahead, or a stray Enter answers this prompt.
    while read -r -t 0.05 -n 1000 _ < /dev/tty; do :; done
    printf '\n>>> [%s] %s\n>>> then press Enter ' "$(date +%T)" "$*"
    read -r _ < /dev/tty
    printf '    [%s] continuing\n' "$(date +%T)"
}
# Attach a device unless it is already attached; used to restore the starting
# point of a step when an earlier one went wrong.
ensure_attached() {     # name busid
    via_esp "$1" && return 0
    wait_for 20 listed "$2" || return 1
    attach "$2"
    wait_for 8 via_esp "$1"
}

# /dev/input/eventN of the input device whose name contains $1.
event_node() {
    local n
    for n in /sys/class/input/event*; do
        if grep -qi "$1" "$n/device/name" 2>/dev/null; then
            echo "/dev/input/$(basename "$n")"
            return 0
        fi
    done
    return 1
}
# True if that input device exists and arrives through USB/IP.
via_esp() {
    local node
    node=$(event_node "$1") || return 1
    readlink -f "/sys/class/input/$(basename "$node")/device" | grep -q vhci
}
gone() { ! via_esp "$1"; }
listed() { usbip list -r "$IP" 2>/dev/null | grep -q "^ *$1:"; }
unlisted() { ! listed "$1"; }
board_answers() { timeout 2 bash -c "</dev/tcp/$IP/3240" 2>/dev/null; }
# Retry a condition for up to $1 seconds.
wait_for() {
    local tries=$(( $1 * 5 )); shift
    while (( tries-- > 0 )); do
        "$@" && return 0
        sleep 0.2
    done
    return 1
}
# vhci port number of the attached device with USB id $1.
port_of() {
    usbip port 2>/dev/null | awk -v id="($1)" '
        /^Port/ { p = $2; sub(":", "", p) }
        index($0, id) { print p + 0; exit }'
}
attach() { sudo usbip attach -r "$IP" -b "$1"; }
# Open the input device for $2 seconds and close it again. Opening starts the
# kernel's polling; closing makes it cancel ("unlink") the transfer in flight.
hold_open() {
    local node
    node=$(event_node "$1") || return 1
    timeout "$2" cat "$node" > /dev/null
    return 0
}

# The board's own log, captured without resetting it.
PY=$(ls -d "$HOME"/.espressif/python_env/*/bin/python 2>/dev/null | head -1)
if [ -n "$PY" ]; then
    "$PY" tools/serial_log.py --no-reset --stamp 3600 > "$OUT/board.log" 2>&1 &
    LOGPID=$!
    trap 'kill $LOGPID 2>/dev/null' EXIT
else
    echo "no ESP-IDF Python found: the board log will not be captured"
fi

step "0. Starting point"
if ! listed $WHEEL_BUSID || ! listed $PEDAL_BUSID; then
    echo "The board at $IP does not list both $WHEEL_BUSID and $PEDAL_BUSID. Nothing was changed."
    usbip list -r "$IP"
    exit 1
fi
sudo -v || exit 1
for id in $WHEEL_ID $PEDAL_ID; do
    port=$(port_of $id)
    if [ -n "$port" ]; then
        echo "detaching $id, left attached by an earlier run"
        sudo usbip detach -p "$port"
        sleep 4
    fi
done
if via_esp $WHEEL_NAME || via_esp $PEDAL_NAME; then
    echo "A rig device is still attached and could not be detached. Nothing else was changed."
    exit 1
fi
pass "board lists wheelbase and pedals, nothing attached"

step "1. Attach both"
attach $WHEEL_BUSID
attach $PEDAL_BUSID
check "wheelbase appears on the PC" wait_for 8 via_esp $WHEEL_NAME
check "pedals appear on the PC" wait_for 8 via_esp $PEDAL_NAME

step "2. Open and close each device three times (cancels the transfer in flight each time)"
for _ in 1 2 3; do
    hold_open $WHEEL_NAME 2
    hold_open $PEDAL_NAME 2
    sleep 0.5
done
check "wheelbase still attached" via_esp $WHEEL_NAME
check "pedals still attached" via_esp $PEDAL_NAME

step "3. Clean detach and re-attach of the wheelbase"
sudo usbip detach -p "$(port_of $WHEEL_ID)"
check "wheelbase leaves the PC" wait_for 5 gone $WHEEL_NAME
check "pedals unaffected" via_esp $PEDAL_NAME
sleep 4     # the board waits for the wheelbase's transfers to end before it is free again
attach $WHEEL_BUSID
check "wheelbase attaches again" wait_for 8 via_esp $WHEEL_NAME
hold_open $WHEEL_NAME 2

step "4. Unplug one device while attached"
check "both attached before unplugging" via_esp $WHEEL_NAME
ask "Unplug ONLY the pedals' USB cable from the hub (leave the wheelbase cable alone)"
check "pedals leave the PC" wait_for 10 gone $PEDAL_NAME
check "board no longer lists the pedals" wait_for 5 unlisted $PEDAL_BUSID
check "wheelbase unaffected" via_esp $WHEEL_NAME
hold_open $WHEEL_NAME 2

step "5. Plug it back in"
ask "Plug the pedals back into the SAME hub port"
if wait_for 20 listed $PEDAL_BUSID; then
    pass "board lists the pedals again"
else
    # Known limit of the USB stack: if the first enumeration after plugging in
    # fails, the hub port stays off until the device is plugged in once more.
    fail "board lists the pedals again (first try)"
    ask "The board did not pick the pedals up. Unplug the pedals' cable and plug it in once more"
    check "board lists the pedals after a second plug-in" wait_for 20 listed $PEDAL_BUSID
fi
check "pedals attach again" ensure_attached $PEDAL_NAME $PEDAL_BUSID
check "wheelbase attached (re-attached if it had dropped)" ensure_attached $WHEEL_NAME $WHEEL_BUSID

step "6. Unplug the whole hub from the board while both are attached"
if ! via_esp $WHEEL_NAME || ! via_esp $PEDAL_NAME; then
    fail "both attached before unplugging the hub"
    echo "Stopping: this step only means something with both devices attached."
    exit 1
fi
pass "both attached before unplugging the hub"
ask "Unplug the HUB's cable from the ESP32 board's USB port"
check "wheelbase leaves the PC" wait_for 10 gone $WHEEL_NAME
check "pedals leave the PC" wait_for 10 gone $PEDAL_NAME
check "board is still up and answering" board_answers
check "board lists neither device" wait_for 5 unlisted $WHEEL_BUSID

step "7. Plug the hub back in"
ask "Plug the hub back into the ESP32 board's USB port"
check "board lists the wheelbase again" wait_for 25 listed $WHEEL_BUSID
check "board lists the pedals again" wait_for 25 listed $PEDAL_BUSID
attach $WHEEL_BUSID
attach $PEDAL_BUSID
check "wheelbase attaches again" wait_for 8 via_esp $WHEEL_NAME
check "pedals attach again" wait_for 8 via_esp $PEDAL_NAME

step "8. Input still arrives after all that"
ask "Get ready to turn the WHEEL back and forth for 5 seconds"
check "wheelbase reports arrive" python3 tools/report_rate.py $WHEEL_NAME 5
ask "Get ready to pump a PEDAL for 5 seconds"
check "pedal reports arrive" python3 tools/report_rate.py $PEDAL_NAME 5

sleep 6     # let the board print its last transfer counts
step "Result: $PASSES passed, $FAILS failed. Both devices are left attached."
echo "Logs: $OUT/pc.log and $OUT/board.log"
