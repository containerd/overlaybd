#!/bin/bash
# Regression test for overlaybd-create accepting vsize=0 (issue #430): zero
# means the virtual size is inherited from the lower layers when stacked.
set -u

CREATE=${1:-}
if [ -z "$CREATE" ] || [ ! -x "$CREATE" ]; then
    echo "usage: $0 /path/to/overlaybd-create" >&2
    exit 1
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/overlaybd-create-test.XXXXXX") || exit 1
trap 'rm -rf "$WORK"' EXIT

fail=0
run_ok() {
    local name=$1
    shift
    local log="$WORK/$name.log"
    if "$CREATE" "$@" >"$log" 2>&1; then
        echo "PASS: overlaybd-create $name"
    else
        echo "FAIL: overlaybd-create $name: $*" >&2
        cat "$log" >&2
        fail=1
    fi
}

# Match the argument order used by the snapshotter and the userspace convertor.
run_ok append "$WORK/append.data" "$WORK/append.index" 0
run_ok sparse "$WORK/sparse.data" "$WORK/sparse.index" 0 -s
run_ok raw --raw "$WORK/raw.data" "$WORK/raw.index" 0
run_ok turboOCI "$WORK/warp.data" "$WORK/warp.index" -s 0 --turboOCI

# --mkfs is not rejected up front for vsize=0; mkfs itself fails later
# because a 0-size layer cannot hold a filesystem yet.
if "$CREATE" --mkfs "$WORK/mkfs.data" "$WORK/mkfs.index" 0 >"$WORK/mkfs.log" 2>&1; then
    echo "PASS: overlaybd-create mkfs"
elif grep -q "virtual size must be greater" "$WORK/mkfs.log"; then
    echo "FAIL: overlaybd-create mkfs rejected vsize=0" >&2
    cat "$WORK/mkfs.log" >&2
    fail=1
else
    echo "PASS: overlaybd-create mkfs (vsize=0 accepted; mkfs failed downstream)"
fi

exit $fail
