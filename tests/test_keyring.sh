#!/usr/bin/env bash
set -euo pipefail
for command in dbus-run-session gnome-keyring-daemon gdbus; do
    command -v "$command" >/dev/null || exit 77
done

# No inherited desktop bus, keyring control socket, or XDG directories.
scratch=$(mktemp -d)
trap 'rm -r -- "$scratch"' EXIT
env -i STAIN_TEST_BUS=private HOME="$scratch" PATH="$PATH" XDG_RUNTIME_DIR="$scratch" dbus-run-session -- bash -euc '
    printf synthetic | gnome-keyring-daemon --unlock --components=secrets --control-directory="$HOME/keyring"
    "$1" save
    "$1" restore
    gdbus call --session --dest org.freedesktop.secrets --object-path /org/freedesktop/secrets \
        --method org.freedesktop.Secret.Service.Lock "[\"/org/freedesktop/secrets/collection/login\"]"
    "$1" unavailable
' bash "$1"
env -i STAIN_TEST_BUS=private HOME="$scratch" DBUS_SESSION_BUS_ADDRESS="unix:path=$scratch/missing" "$1" unavailable
