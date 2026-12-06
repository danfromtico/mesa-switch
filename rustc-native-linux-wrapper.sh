#!/bin/bash
# Build proc macros (and other host-side Rust) with the host x86_64 Rust compiler,
# NOT the aarch64 cross compiler. Proc macros run on the build machine.
set -e

if [ -n "${MESA_SWITCH_NATIVE_RUSTC:-}" ]; then
    RUSTC_BIN="$MESA_SWITCH_NATIVE_RUSTC"
elif [ -n "${MESA_SWITCH_RUSTC:-}" ]; then
    RUSTC_BIN="$MESA_SWITCH_RUSTC"
elif [ -x /root/.cargo/bin/rustc ]; then
    RUSTC_BIN=/root/.cargo/bin/rustc
else
    RUSTC_BIN="$(command -v rustc)"
fi

# Drop any -Clinker=... that meson may have recorded from the cross (aarch64)
# compiler, so the host linker is used for host-side proc-macro shared objects.
ARGS=()
skip_next=0
for arg in "$@"; do
    if [ "$skip_next" -eq 1 ]; then
        skip_next=0
        case "$arg" in
            linker=*) continue ;;
        esac
        ARGS+=("-C" "$arg")
        continue
    fi
    case "$arg" in
        -Clinker=*) continue ;;
        -C) skip_next=1 ;;
        *) ARGS+=("$arg") ;;
    esac
done

exec "$RUSTC_BIN" "${ARGS[@]}"
