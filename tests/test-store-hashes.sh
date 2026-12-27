#!/bin/sh
# A mapped store path is rewritten wherever its hash stands, which is how Nix
# finds a reference: not only where "/nix/store/<hash>-<name>" is spelled out.
# What these cases have in common is that a patched package kept pointing at
# the package it was made from.

. "$(dirname "$0")/test-helper.sh"

check_nix_available
check_patchnar_available

WORKDIR=$(create_workdir)
setup_workdir_cleanup "$WORKDIR"
cd "$WORKDIR"

SELF=0c3hagp7a51zbs8mqa05hdbw3a4q9k0y-self-1.0
NEW_SELF=1d4ibhq8b62acs9nrb16idcx4b5r0l1z-self-1.0
DEP=2f5jcir9c73bds0psc27jfdy5c6s1m2a-dep-2.0
NEW_DEP=3g6kdjs0d84cfs1qsd38kgfz6d7s2n3b-dep-2.0
# A dependency replaced by one of another name, as glibc is.
LIBC=4h7lfks1f95dgs2rsf49lhg07f8s3p4c-glibc-2.42-103
NEW_LIBC=5i8mgls2g06fhs3ssg50mih18g9s4q5d-glibc-2.42-a1-gbc

DEP_ALIAS=/data/data/a.x/@/AAAAAAAAAAAAAAAAAAAAAAAAAAAdep-2.0
LIBC_ALIAS=/data/data/a.x/@/BBBBBBBBBBBBBBBBBBBBBBBBBBBglibc-2.42-103

cat > mappings.txt << EOF2
/nix/store/$DEP $DEP_ALIAS
/nix/store/$LIBC $LIBC_ALIAS
EOF2
cat > real-mappings.txt << EOF2
$DEP_ALIAS /prefix/nix/store/$NEW_DEP
$LIBC_ALIAS /prefix/nix/store/$NEW_LIBC
EOF2

mkdir -p pkg/bin pkg/lib "pkg/share/gdb/auto-load/nix/store/$SELF/lib"
echo data > pkg/lib/real.so
ln -s "../../$SELF/lib/real.so" pkg/lib/self_link
ln -s "../../$DEP/lib/dep.so" pkg/lib/dep_link
ln -s "../../$LIBC/lib/ld-linux.so" pkg/bin/ld.so
printf 'z\150nix/store/%s/lib/x.py\0' "$SELF" > pkg/lib/x.pyc
printf 'see /nix/store/%s/bin/dep\0' "$DEP" > pkg/lib/data.bin
echo "# loader" > "pkg/share/gdb/auto-load/nix/store/$SELF/lib/real.so-gdb.py"

create_test_nar pkg input.nar
run_patchnar --mappings mappings.txt --real-mappings real-mappings.txt \
    --self-mapping "/nix/store/$SELF /nix/store/$NEW_SELF" < input.nar > output.nar

text=$(strings output.nar)
names=$(nix nar ls --recursive output.nar / 2>/dev/null)

echo "Testing hashes outside a whole store path..."
assert_contains "$text" "../../$NEW_SELF/lib/real.so" \
    "relative symlink into the package itself"
assert_contains "$text" "../../$NEW_DEP/lib/dep.so" \
    "relative symlink into a dependency"
assert_contains "$text" "../../$NEW_LIBC/lib/ld-linux.so" \
    "relative symlink into a renamed dependency takes the new name"
assert_contains "$text" "nix/store/$NEW_SELF/lib/x.py" \
    "path without its first slash in a binary file"
assert_contains "$names" "share/gdb/auto-load/nix/store/$NEW_SELF/lib/real.so-gdb.py" \
    "directory named after the package"

echo ""
echo "Testing a whole store path..."
assert_contains "$text" "see $DEP_ALIAS/bin/dep" \
    "whole path in a binary file becomes the alias"

echo ""
echo "Testing that no reference to what was mapped is left..."
for old in "$SELF" "$DEP" "$LIBC"; do
    hash=${old%%-*}
    if grep -q "$hash" output.nar; then
        log_fail "hash of $old is gone" "(absent)" "(still there)"
    else
        log_pass "hash of $old is gone"
    fi
done

print_summary
