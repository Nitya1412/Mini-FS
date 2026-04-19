#!/bin/bash
# ─────────────────────────────────────────────
#  test_unionfs.sh  —  Mini-UnionFS Test Suite
#  Place in the same directory as mini_unionfs binary and run:
#      bash test_unionfs.sh
# ─────────────────────────────────────────────

FUSE_BINARY="./mini_unionfs"
TEST_DIR="./unionfs_test_env"
LOWER_DIR="$TEST_DIR/lower"
UPPER_DIR="$TEST_DIR/upper"
MOUNT_DIR="$TEST_DIR/mnt"

GREEN='\033[0;32m'
RED='\033[0;31m'
YELLOW='\033[1;33m'
NC='\033[0m'

PASS=0
FAIL=0

pass() { echo -e "${GREEN}PASSED${NC}"; ((PASS++)); }
fail() { echo -e "${RED}FAILED${NC}  ← $1"; ((FAIL++)); }

# ── Prerequisite check ──────────────────────
if [ ! -f "$FUSE_BINARY" ]; then
    echo -e "${RED}ERROR:${NC} Binary '$FUSE_BINARY' not found. Run 'make' first."
    exit 1
fi

echo "============================================"
echo "  Mini-UnionFS Test Suite"
echo "============================================"

# ── Setup ────────────────────────────────────
rm -rf "$TEST_DIR"
mkdir -p "$LOWER_DIR" "$UPPER_DIR" "$MOUNT_DIR"

echo "base_only_content"  > "$LOWER_DIR/base.txt"
echo "to_be_deleted"      > "$LOWER_DIR/delete_me.txt"
echo "lower_version"      > "$LOWER_DIR/shared.txt"
echo "upper_version"      > "$UPPER_DIR/shared.txt"
mkdir -p "$LOWER_DIR/subdir"
echo "subfile"            > "$LOWER_DIR/subdir/deep.txt"

# Mount
"$FUSE_BINARY" "$LOWER_DIR" "$UPPER_DIR" "$MOUNT_DIR" -f &
FUSE_PID=$!
sleep 1

# Verify mount succeeded
if ! mountpoint -q "$MOUNT_DIR" 2>/dev/null; then
    # Try alternate check
    if ! ls "$MOUNT_DIR" &>/dev/null; then
        echo -e "${RED}ERROR:${NC} Mount failed. Check FUSE is installed."
        kill "$FUSE_PID" 2>/dev/null
        rm -rf "$TEST_DIR"
        exit 1
    fi
fi

# ── Tests ────────────────────────────────────

echo ""
echo "--- Layer Visibility ---"

echo -n "Test 1: Read lower-only file... "
if grep -q "base_only_content" "$MOUNT_DIR/base.txt" 2>/dev/null; then pass
else fail "base.txt not visible or wrong content"; fi

echo -n "Test 2: Upper takes precedence over lower... "
if grep -q "upper_version" "$MOUNT_DIR/shared.txt" 2>/dev/null; then pass
else fail "shared.txt should show upper_version"; fi

echo ""
echo "--- Copy-on-Write ---"

echo -n "Test 3: CoW on append... "
echo "modified_content" >> "$MOUNT_DIR/base.txt" 2>/dev/null
sleep 0.2
V_MNT=$(grep -c "modified_content" "$MOUNT_DIR/base.txt"  2>/dev/null || echo 0 | tr -d '[:space:]')
V_UPR=$(grep -c "modified_content" "$UPPER_DIR/base.txt"  2>/dev/null || echo 0 | tr -d '[:space:]')
V_LWR=$(grep -c "modified_content" "$LOWER_DIR/base.txt"  2>/dev/null || echo 0 | tr -d '[:space:]')
if [ "$V_MNT" -ge 1 ] && [ "$V_UPR" -ge 1 ] && [ "$V_LWR" -eq 0 ]; then pass
else fail "mnt=$V_MNT upr=$V_UPR lwr=$V_LWR (expected >=1, >=1, 0)"; fi

echo -n "Test 4: Lower file untouched after CoW... "
if grep -q "base_only_content" "$LOWER_DIR/base.txt" 2>/dev/null; then pass
else fail "lower base.txt original content missing"; fi

echo ""
echo "--- Whiteout / Deletion ---"

echo -n "Test 5: Whiteout mechanism... "
rm "$MOUNT_DIR/delete_me.txt" 2>/dev/null
sleep 0.2
WH_EXISTS=0; [ -f "$UPPER_DIR/.wh.delete_me.txt" ] && WH_EXISTS=1
LWR_EXISTS=0; [ -f "$LOWER_DIR/delete_me.txt" ]    && LWR_EXISTS=1
MNT_GONE=0;  [ ! -f "$MOUNT_DIR/delete_me.txt" ]   && MNT_GONE=1
if [ $WH_EXISTS -eq 1 ] && [ $LWR_EXISTS -eq 1 ] && [ $MNT_GONE -eq 1 ]; then pass
else fail "wh=$WH_EXISTS lwr_intact=$LWR_EXISTS mnt_gone=$MNT_GONE"; fi

echo ""
echo "--- Create & New Files ---"

echo -n "Test 6: Create new file in mount... "
echo "new_content" > "$MOUNT_DIR/new_file.txt" 2>/dev/null
sleep 0.2
if grep -q "new_content" "$UPPER_DIR/new_file.txt" 2>/dev/null && \
   grep -q "new_content" "$MOUNT_DIR/new_file.txt" 2>/dev/null; then pass
else fail "new_file.txt not created in upper or not visible"; fi

echo -n "Test 7: New file NOT in lower... "
if [ ! -f "$LOWER_DIR/new_file.txt" ]; then pass
else fail "new_file.txt should not appear in lower_dir"; fi

echo ""
echo "--- Directory Operations ---"

echo -n "Test 8: Subdirectory visible from lower... "
if [ -d "$MOUNT_DIR/subdir" ] && grep -q "subfile" "$MOUNT_DIR/subdir/deep.txt" 2>/dev/null; then pass
else fail "subdir or deep.txt not visible"; fi

echo -n "Test 9: mkdir creates dir in upper only... "
mkdir "$MOUNT_DIR/newdir" 2>/dev/null
sleep 0.2
if [ -d "$UPPER_DIR/newdir" ] && [ ! -d "$LOWER_DIR/newdir" ]; then pass
else fail "newdir: upper=$([ -d "$UPPER_DIR/newdir" ] && echo yes || echo no) lower=$([ -d "$LOWER_DIR/newdir" ] && echo yes || echo no)"; fi

echo ""
echo "--- readdir merge ---"

echo -n "Test 10: readdir shows merged listing (no duplicates)... "
COUNT=$(ls "$MOUNT_DIR" 2>/dev/null | sort | uniq -d | wc -l)
if [ "$COUNT" -eq 0 ]; then pass
else fail "duplicates found in readdir: $COUNT"; fi

# ── Teardown ─────────────────────────────────
echo ""
fusermount3 -u "$MOUNT_DIR" 2>/dev/null || \
    fusermount -u "$MOUNT_DIR" 2>/dev/null || \
    umount "$MOUNT_DIR" 2>/dev/null
kill "$FUSE_PID" 2>/dev/null
wait "$FUSE_PID" 2>/dev/null
rm -rf "$TEST_DIR"

echo ""
echo "============================================"
echo -e "  Results: ${GREEN}${PASS} passed${NC}  ${RED}${FAIL} failed${NC}"
echo "============================================"

[ $FAIL -eq 0 ] && exit 0 || exit 1
