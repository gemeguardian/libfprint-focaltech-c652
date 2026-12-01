#!/usr/bin/env bash
# Opt-in device-specific workaround. Original runtime policy must be auto.
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
source_rule="$(pwd -P)/config/99-focaltech-c652-power.rules"
target_rule=/etc/udev/rules.d/99-focaltech-c652-power.rules
if [[ $(id -u) != 0 || $# != 1 || ( "$1" != --apply && "$1" != --rollback ) ]]; then
    echo "Usage: sudo bash $0 --apply|--rollback" >&2
    exit 2
fi
reader_nodes() {
    local node
    for node in /sys/bus/usb/devices/*; do
        if [[ -r "$node/idVendor" && -r "$node/idProduct" ]] &&
           [[ $(cat "$node/idVendor") == 2808 && $(cat "$node/idProduct") == c652 ]]; then
            printf '%s\n' "$node"
        fi
    done
}
mapfile -t nodes < <(reader_nodes)
if [[ ${#nodes[@]} == 0 && "$1" == --apply ]]; then
    echo 'Reader 2808:c652 is not present; configuration was not changed.' >&2
    exit 1
fi
if [[ -e "$target_rule" || -L "$target_rule" ]]; then
    if [[ -L "$target_rule" ]] || ! cmp -s -- "$source_rule" "$target_rule"; then
        echo "An unrelated rule already exists: $target_rule; manual review is required." >&2
        exit 1
    fi
elif [[ "$1" == --rollback ]]; then
    echo 'The managed rule is absent; no changes needed.'
    exit 0
else
    for node in "${nodes[@]}"; do
        if [[ $(cat "$node/power/control") != auto ]]; then
            echo 'The original policy is not auto; manual review is required.' >&2
            exit 1
        fi
    done
fi
was_active=0
if systemctl is-active --quiet fprintd.service; then was_active=1; fi
finish() {
    local result=$?
    trap - EXIT
    if [[ "$was_active" == 1 ]]; then
        systemctl start fprintd.service || result=1
    else
        systemctl stop fprintd.service || result=1
    fi
    exit "$result"
}
trap finish EXIT
printf 'Rollback: sudo bash %q --rollback\n' "$(pwd -P)/scripts/configure-reader-power.sh"
systemctl stop fprintd.service
if [[ "$1" == --apply ]]; then
    install -m 644 -- "$source_rule" "$target_rule"
else
    rm -- "$target_rule"
fi
udevadm control --reload-rules
udevadm trigger --action=change --subsystem-match=usb \
    --attr-match=idVendor=2808 --attr-match=idProduct=c652
udevadm settle --timeout=10
mode=on
if [[ "$1" == --rollback ]]; then mode=auto; fi
# Waking a suspended reader may cause it to re-enumerate once. Re-find it.
for attempt in {1..24}; do
    mapfile -t nodes < <(reader_nodes)
    if [[ ${#nodes[@]} == 0 && "$1" == --rollback ]]; then
        echo 'Rule removed. Reader absent; the original policy will apply when connected.'
        exit 0
    fi
    ready=1
    if [[ ${#nodes[@]} == 0 ]]; then ready=0; fi
    for node in "${nodes[@]}"; do
        if ! printf '%s\n' "$mode" > "$node/power/control"; then ready=0; continue; fi
        if [[ $(cat "$node/power/control") != "$mode" ]]; then ready=0; fi
        if [[ "$mode" == on && $(cat "$node/power/runtime_status") != active ]]; then ready=0; fi
    done
    if [[ "$ready" == 1 ]]; then
        echo "Reader power policy: $mode"
        exit 0
    fi
    sleep 0.25
done
echo 'Policy written, but the device state could not be confirmed. Check the system journal.' >&2
exit 1
