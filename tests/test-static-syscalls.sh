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
build relro -static -fno-pie -no-pie -Wl,-z,stack-size=65536
# LLVM's linker writes no notes.  Without any, the detours take the place of
# another entry.
"$READELF" -lW relro | awk '$2 ~ /^0x/ { if ($1 == "NOTE") print 64 + n * 56; n++ }' |
    while read -r at; do
        printf '\005' | dd of=relro bs=1 seek="$at" conv=notrunc 2> /dev/null
    done
if "$READELF" -lW relro | grep -q NOTE; then fail "there is a note"; fi
$CC -shared -nostdlib -o lib.so -x c /dev/null

for program in fixed pie relro; do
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

# musl takes the stack size of threads from this entry.
"$READELF" -lW relro.new | grep -q 'GNU_STACK.* 0x010000 ' || fail "the stack size is gone"

if "$PATCHELF" --android-syscalls lib.so 2> message; then fail "a library was patched"; fi
grep -q "not a static program" message || fail "message: $(cat message)"
