#!/usr/bin/env bash
# Opt-in device-specific workaround; persist each reader's original policy.
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
source_rule="$(pwd -P)/config/99-focaltech-c652-power.rules"
target_rule=/etc/udev/rules.d/99-focaltech-c652-power.rules
state_dir=/var/lib/focaltech-c652-power
state_file="$state_dir/original-policy"
umask 077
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
managed=0
if [[ -e "$target_rule" || -L "$target_rule" ]]; then
    if [[ -L "$target_rule" ]] || ! cmp -s -- "$source_rule" "$target_rule"; then
        echo "An unrelated rule already exists: $target_rule; manual review is required." >&2
        exit 1
    fi
    managed=1
fi
if [[ -L "$state_dir" || -L "$state_file" ]]; then
    echo 'Refusing a symlink in the saved power-policy state.' >&2
    exit 1
fi
if [[ "$1" == --apply && "$managed" == 1 ]]; then
    ready=1
    for node in "${nodes[@]}"; do
        if [[ $(cat "$node/power/control") != on ||
              $(cat "$node/power/runtime_status") != active ]]; then ready=0; fi
    done
    if [[ "$ready" == 1 ]]; then
        echo 'Reader power policy is already on/active; no changes needed.'
        exit 0
    fi
fi
if [[ "$1" == --rollback && "$managed" == 0 && ! -e "$state_file" ]]; then
    echo 'The managed rule is absent; no changes needed.'
    exit 0
fi
declare -A original=()
if [[ -f "$state_file" ]]; then
    while read -r name mode extra; do
        if [[ ! "$name" =~ ^[0-9]+-[0-9]+(\.[0-9]+)*$ ||
              ( "$mode" != auto && "$mode" != on ) || -n "$extra" ||
              -n "${original[$name]+present}" ]]; then
            echo 'Invalid saved power-policy state; manual review is required.' >&2
            exit 1
        fi
        original[$name]=$mode
    done < "$state_file"
    if [[ ${#original[@]} == 0 ]]; then echo 'Empty saved power-policy state.' >&2; exit 1; fi
elif [[ "$managed" == 1 ]]; then
    echo 'Original power policy was not recorded by this installation; manual rollback is required.' >&2
    exit 1
fi
if [[ "$1" == --apply && "$managed" == 0 ]]; then
    if [[ -e "$state_file" ]]; then
        echo 'Saved state from an interrupted operation exists; run --rollback first.' >&2
        exit 1
    fi
    for node in "${nodes[@]}"; do
        mode=$(cat "$node/power/control")
        if [[ "$mode" != auto && "$mode" != on ]]; then
            echo 'Unrecognized original runtime policy.' >&2; exit 1
        fi
        original[${node##*/}]=$mode
    done
    mkdir -p -m 700 -- "$state_dir"
    temp_state=$(mktemp "$state_dir/original-policy.XXXXXX")
    for name in "${!original[@]}"; do printf '%s %s\n' "$name" "${original[$name]}"; done > "$temp_state"
    mv -- "$temp_state" "$state_file"
fi
for node in "${nodes[@]}"; do
    if [[ -z "${original[${node##*/}]+present}" ]]; then
        echo 'No saved policy for a connected reader; manual review is required.' >&2
        exit 1
    fi
done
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
    rm -f -- "$target_rule"
fi
udevadm control --reload-rules
udevadm trigger --action=change --subsystem-match=usb \
    --attr-match=idVendor=2808 --attr-match=idProduct=c652
udevadm settle --timeout=10
# Waking a suspended reader may cause it to re-enumerate once. Re-find it.
for attempt in {1..24}; do
    mapfile -t nodes < <(reader_nodes)
    if [[ ${#nodes[@]} == 0 && "$1" == --rollback ]]; then
        echo 'Reader absent; saved policy retained. Connect it and rerun --rollback.' >&2
        exit 1
    fi
    ready=1
    if [[ ${#nodes[@]} == 0 ]]; then ready=0; fi
    for node in "${nodes[@]}"; do
        mode=on
        if [[ "$1" == --rollback ]]; then
            mode=${original[${node##*/}]:-}
            if [[ -z "$mode" ]]; then ready=0; continue; fi
        fi
        if ! printf '%s\n' "$mode" > "$node/power/control"; then ready=0; continue; fi
        if [[ $(cat "$node/power/control") != "$mode" ]]; then ready=0; fi
        if [[ "$mode" == on && $(cat "$node/power/runtime_status") != active ]]; then ready=0; fi
    done
    if [[ "$ready" == 1 ]]; then
        if [[ "$1" == --rollback ]]; then
            for name in "${!original[@]}"; do
                present=0
                for node in "${nodes[@]}"; do
                    if [[ ${node##*/} == "$name" ]]; then present=1; break; fi
                done
                if [[ "$present" == 0 ]]; then
                    echo 'Some readers are absent; saved state retained. Reconnect and rerun --rollback.' >&2
                    exit 1
                fi
            done
            rm -- "$state_file"
        fi
        echo "Reader power policy applied: $1"
        exit 0
    fi
    sleep 0.25
done
echo 'Policy written, but the device state could not be confirmed. Check the system journal.' >&2
exit 1
