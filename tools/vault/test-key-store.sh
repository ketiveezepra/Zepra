#!/bin/sh
# Runs the vault's system key store test against a throwaway GNOME Keyring on its
# own D-Bus session, with its own home folder. The user's keyring is not touched.
# Usage: tools/vault/test-key-store.sh [path to vault_tests]
set -eu
tests=$(realpath "${1:-build_release/bin/vault_tests}")
home=$(mktemp -d)
trap 'rm -rf "$home"' EXIT
mkdir -m 700 "$home/run"
env -u DISPLAY -u WAYLAND_DISPLAY -u GNOME_KEYRING_CONTROL -u DBUS_SESSION_BUS_ADDRESS \
    HOME="$home" XDG_DATA_HOME="$home/data" XDG_CONFIG_HOME="$home/config" XDG_CACHE_HOME="$home/cache" \
    XDG_RUNTIME_DIR="$home/run" ZEPRA_TEST_SYSTEM_KEY_STORE=1 \
    dbus-run-session -- sh -c '
        printf throwaway | gnome-keyring-daemon --unlock --components=secrets >/dev/null
        "$1" --gtest_filter="VaultKeyStore.*"' sh "$tests"
