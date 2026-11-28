#!/usr/bin/env bash
# Build the KernelSU manager with the project keystore.
#
# The `org.lsposed.lsplugin.apksign` plugin reads Gradle *project properties*
# (-PKEYSTORE_FILE=... etc.), not sign.properties. Without them it silently
# signs with the debug key, the kernel refuses to crown the result, and the
# manager shows "Not installed" forever. This script bridges the two.
set -eu
cd "$(dirname "$0")"

PROPS=sign.properties
if [ ! -f "$PROPS" ]; then
    echo "missing $PROPS — create it with KEYSTORE_FILE / KEYSTORE_PASSWORD /" >&2
    echo "KEY_ALIAS / KEY_PASSWORD (see README, 'The manager')." >&2
    exit 1
fi

get() { sed -n "s/^$1=//p" "$PROPS" | head -1; }

KS=$(get KEYSTORE_FILE)
[ -n "$KS" ] || { echo "KEYSTORE_FILE missing from $PROPS" >&2; exit 1; }

# Gradle/JDK need a Windows path on Windows; cygpath converts MSYS paths.
abspath() {
    case "$1" in
        /*) printf '%s' "$1" ;;
        *) printf '%s/%s' "$(pwd)" "$1" ;;
    esac
}
KS_ABS=$(abspath "$KS")
if command -v cygpath >/dev/null 2>&1; then
    KS_ABS=$(cygpath -m "$KS_ABS")
fi

exec ./gradlew :app:assembleRelease \
    -PKEYSTORE_FILE="$KS_ABS" \
    -PKEYSTORE_PASSWORD="$(get KEYSTORE_PASSWORD)" \
    -PKEY_ALIAS="$(get KEY_ALIAS)" \
    -PKEY_PASSWORD="$(get KEY_PASSWORD)" \
    "$@"
