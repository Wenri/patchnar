#!/bin/sh
# Static programs for arm64 answer the system calls that Android blocks.
set -eu

if test "$(uname -m)" != aarch64 || test "$(uname)" != Linux; then
    exit 77
fi

here="$(cd "$(dirname "$0")" && pwd)"
PATCHELF=${PATCHELF:-../src/patchelf}
PATCHELF="$(cd "$(dirname "$PATCHELF")" && pwd)/$(basename "$PATCHELF")"
READELF=${READELF:-readelf}
CC=${CC:-cc}

workdir=$(mktemp -d "${TMPDIR:-/tmp}/test-workdir-static-XXXXXX")
trap 'rm -rf "$workdir"' EXIT HUP INT TERM
cd "$workdir"

fail() { echo "FAIL: $*"; exit 1; }

# Deliberate word splitting permits configured compiler commands such as ccache.
build() {
    output=$1; shift
    $CC -O1 -nostdlib -ffreestanding -fno-stack-protector -fno-builtin \
        "$here/static-syscalls-fixture.c" -o "$output" "$@"
}
build fixed -static -fno-pie -no-pie
build pie -static-pie -fPIE

# Make the entries of a type in the program header ones that mean nothing.
blot() {
    "$READELF" -lW "$2" |
        awk -v type="$1" '$2 ~ /^0x/ { if ($1 == type) print 64 + n * 56; n++ }' |
        while read -r at; do
            printf '\005' | dd of="$2" bs=1 seek="$at" conv=notrunc 2> /dev/null
        done
    if has "$2" "$1"; then fail "$2 still has $1"; fi
}
has() { "$READELF" -lW "$1" | grep -q "^ *$2 "; }

# LLVM's linker writes no notes: the detours take the place of another entry.
build relro -static -fno-pie -no-pie
blot NOTE relro
build stack -static -fno-pie -no-pie
blot NOTE stack; blot GNU_RELRO stack
# And here none is left, since musl takes the stacks of threads from this one.
build none -static -fno-pie -no-pie -Wl,-z,stack-size=65536
blot NOTE none; blot GNU_RELRO none

$CC -shared -nostdlib -o lib.so -x c /dev/null

for program in fixed pie relro stack; do
    echo "== $program"
    if ./$program > before 2>&1; then fail "$program passes without the patch"; fi
    "$PATCHELF" --android-syscalls --output $program.new $program
    chmod +x $program.new
    ./$program.new || fail "$program"

    # The kernel wants the segments in the order of their addresses, and the
    # table of them stays where it was.
    "$READELF" -lW $program.new | awk '$1 == "LOAD" { print $3 }' > loads
    LC_ALL=C sort -c loads || fail "$program: order of the segments"
    test "$("$READELF" -lW $program | sed -n 's/^There are //p')" = \
         "$("$READELF" -lW $program.new | sed -n 's/^There are //p')" \
        || fail "$program: the program header moved"

    "$PATCHELF" --android-syscalls --output $program.twice $program.new
    cmp $program.new $program.twice || fail "$program: patched twice"
done

has relro.new GNU_STACK || fail "relro: the entry for the stack is gone"
"$PATCHELF" --android-syscalls --output none.new none
has none.new 'GNU_STACK .* 0x010000 .*' || fail "none: the stack size is gone"

if "$PATCHELF" --android-syscalls lib.so 2> message; then fail "a library was patched"; fi
grep -q "not a static program" message || fail "message: $(cat message)"
