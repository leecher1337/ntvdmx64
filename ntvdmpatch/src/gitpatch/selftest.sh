#!/usr/bin/env bash
#
# selftest.sh - end-to-end proof of the gitpatch engine on a synthetic source
# tree (so it runs anywhere, without the real non-shippable NT source).
#
# It builds a pristine tree + two CHAINED normal-diff patches (the 2nd's line
# numbers depend on the 1st, plus it creates a brand-new file), then exercises:
#   * clean-mode bootstrap   (base = pristine)
#   * patched-mode bootstrap (base recovered by reverse-applying patches)
#   * generate  (regenerate .patch files from git)
#   * verify    (regenerated patches reproduce HEAD)
#   * byte-identity of regenerated patches vs the originals
#
# set -eu (no pipefail): `git … | grep -q X` is intentional here, and pipefail
# would misreport such pipes as failed when grep -q exits early and SIGPIPEs the
# upstream command (a timing-dependent false negative).
set -eu
export LC_ALL=C
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
GP="$HERE/gitpatch.sh"

T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
PR="$T/patchroot"                 # fake PATCHROOT (ntvdmpatch)
PRISTINE="$T/pristine/private"    # fake clean source tree (= BASEPATH)
PATCHED="$T/patched/private"      # fake fully-patched source tree
mkdir -p "$PR/patches/common" "$PR/patches/minnt" "$PRISTINE/mvdm/test"

ok()  { echo "  PASS: $*"; }
bad() { echo "  FAIL: $*"; exit 1; }

# --- 1. pristine source -----------------------------------------------------
cat > "$PRISTINE/mvdm/test/foo.c" <<'EOF'
#include <stdio.h>

int main(void)
{
    int a = 1;
    int b = 2;
    return a + b;
}
EOF

# --- 2. craft two chained patches in the real NT format ---------------------
mkhdr() { # $1 relpath -> two header lines with NT4/nt backslash prefixes
  local bs; bs=$(printf '%s' "$1" | tr '/' '\\')
  printf -- '--- NT4\\private\\%s\n+++ nt\\private\\%s\n' "$bs" "$bs"
}

# Patch 1: edit foo.c (change b, add a line).
work=$(mktemp -d)
cp "$PRISTINE/mvdm/test/foo.c" "$work/foo.c"
cat > "$work/foo.c" <<'EOF'
#include <stdio.h>

int main(void)
{
    int a = 1;
    int b = 20;
    int c = 3;
    return a + b + c;
}
EOF
{ mkhdr mvdm/test/foo.c; diff --normal "$PRISTINE/mvdm/test/foo.c" "$work/foo.c" || true; } \
  > "$PR/patches/common/a_edit.patch"

# Patch 2 (chained): further edit the ALREADY-patched foo.c + create new bar.c.
cp "$work/foo.c" "$work/foo2.c"
cat > "$work/foo2.c" <<'EOF'
#include <stdio.h>

int main(void)
{
    int a = 10;
    int b = 20;
    int c = 3;
    return a + b + c;
}
EOF
cat > "$work/bar.c" <<'EOF'
/* brand new file added by patch */
void bar(void) {}
EOF
{
  mkhdr mvdm/test/foo.c; diff --normal "$work/foo.c" "$work/foo2.c" || true
  mkhdr mvdm/test/bar.c; diff --normal /dev/null "$work/bar.c" || true
} > "$PR/patches/common/b_more.patch"

echo "== synthetic patches =="
echo "--- a_edit.patch ---"; cat "$PR/patches/common/a_edit.patch"
echo "--- b_more.patch ---"; cat "$PR/patches/common/b_more.patch"

# --- 3. build the fully-patched tree (for patched-mode test) ----------------
cp -r "$T/pristine" "$T/patched"
apply_to() { # apply $2 into dir $1, pre-creating any missing target file
  local dir="$1" pf="$2" rel
  grep '^--- ' "$pf" | sed -e 's/^--- //' -e 's/[[:space:]]*$//' | tr '\\' '/' \
    | sed 's#^NT4/private/##' | while IFS= read -r rel; do
      [ -e "$dir/$rel" ] || { mkdir -p "$dir/$(dirname "$rel")"; : > "$dir/$rel"; }
    done
  ( cd "$dir" && patch -s -N -p2 -i <(awk '/^--- |^\+\+\+ /{gsub(/\\/,"/")}1' "$pf") )
}
apply_to "$PATCHED" "$PR/patches/common/a_edit.patch"
apply_to "$PATCHED" "$PR/patches/common/b_more.patch"

run_gp() { GP_PATCHROOT="$PR" GP_GITREPO="$T/gitrepo" bash "$GP" "$@"; }

# Keep golden copies of the originals for byte comparison.
golden=$(mktemp -d); cp -r "$PR/patches" "$golden/"

assert_identical() {
  for f in a_edit.patch b_more.patch; do
    if cmp -s "$golden/patches/common/$f" "$PR/patches/common/$f"; then
      ok "byte-identical: $f"
    else
      echo "    diff for $f:"; diff "$golden/patches/common/$f" "$PR/patches/common/$f" | sed 's/^/      /'
      bad "regenerated $f differs from original"
    fi
  done
}

# ===========================================================================
echo; echo "########## TEST A: clean-mode bootstrap ##########"
rm -rf "$T/gitrepo"
run_gp bootstrap --src "$PRISTINE" --mode clean --force
echo "git history:"; git -C "$T/gitrepo" log --oneline | sed 's/^/  /'
# wipe the .patch files, then regenerate them from git only
rm -f "$PR"/patches/common/*.patch
run_gp generate --check
assert_identical
cp -r "$golden/patches" "$PR/"   # restore originals for next test

echo; echo "########## TEST B: patched-mode bootstrap (reverse-apply) ##########"
rm -rf "$T/gitrepo"
run_gp bootstrap --src "$PATCHED" --mode patched --force
echo "git history:"; git -C "$T/gitrepo" log --oneline | sed 's/^/  /'
# confirm base really lacks the patch-created file
if git -C "$T/gitrepo" cat-file -e "$(git -C "$T/gitrepo" rev-list --max-parents=0 HEAD):mvdm/test/bar.c" 2>/dev/null; then
  bad "base wrongly contains patch-created bar.c"
else
  ok "base correctly lacks patch-created bar.c"
fi
rm -f "$PR"/patches/common/*.patch
run_gp generate --check
assert_identical

echo; echo "########## TEST C: newfiles detection ##########"
nf=$(run_gp newfiles --src "$PRISTINE")
if [ "$nf" = "mvdm/test/bar.c" ]; then ok "newfiles reports: $nf"; else bad "newfiles wrong: '$nf'"; fi

echo; echo "########## TEST D: Index/SVN-style header round-trips ##########"
# Fresh isolated setup with an Index: style patch (CRLF, like cvidcheap.patch).
PRI2="$T/pri2/private"; mkdir -p "$PRI2/mvdm/x"
printf 'one\r\ntwo\r\nthree\r\n' > "$PRI2/mvdm/x/qux.c"   # CRLF source, like real NT source
SEP='==================================================================='
{                                                          # CRLF Index-style patch with a 'c' (change) hunk
  printf 'Index: nt/private/mvdm/x/qux.c\r\n'
  printf '%s\r\n' "$SEP"
  printf '2c2\r\n'
  printf '< two\r\n'
  printf '%s\r\n' '---'
  printf '> TWO\r\n'
} > "$PR/patches/common/c_index.patch"
rm -f "$PR"/patches/common/a_edit.patch "$PR"/patches/common/b_more.patch
golden2=$(cat "$PR/patches/common/c_index.patch")
rm -rf "$T/gitrepo"
run_gp bootstrap --src "$PRI2" --mode clean --force >/dev/null
rm -f "$PR"/patches/common/c_index.patch
run_gp generate --check >/dev/null
if grep -q '^Index: ' "$PR/patches/common/c_index.patch"; then ok "Index-style header preserved"; else bad "lost Index-style header"; fi
if [ "$(cat "$PR/patches/common/c_index.patch")" = "$golden2" ]; then ok "Index-style byte-identical (incl. CRLF)"; else
  diff <(printf '%s' "$golden2") "$PR/patches/common/c_index.patch" | cat -A | sed 's/^/    /'; bad "Index-style differs"
fi

echo; echo "########## TEST E: scope (core vs all) ##########"
# Restore exactly the two original common patches (drop TEST D leftovers) and
# add an experimental vesa patch + target.
rm -f "$PR"/patches/common/*.patch
cp "$golden"/patches/common/*.patch "$PR/patches/common/"
mkdir -p "$PR/experimental/vesa" "$PRISTINE/mvdm/v"
printf 'p\nq\nr\n' > "$PRISTINE/mvdm/v/vid.c"
printf -- '--- NT4\\private\\mvdm\\v\\vid.c\n+++ nt\\private\\mvdm\\v\\vid.c\n2c2\n< q\n---\n> Q\n' > "$PR/experimental/vesa/vesa.patch"

# Default (core) must EXCLUDE experimental:
ord_core=$(GP_PATCHROOT="$PR" GP_SCOPE=core bash "$GP" order | grep -c vesa || true)
[ "$ord_core" = 0 ] && ok "order --scope core excludes experimental" || bad "core scope leaked experimental"
ord_all=$(GP_PATCHROOT="$PR" GP_SCOPE=all bash "$GP" order | grep -c vesa || true)
[ "$ord_all" = 1 ] && ok "order --scope all includes experimental" || bad "all scope missing experimental"

# bootstrap --scope core: vesa.patch must NOT be committed.
rm -rf "$T/gitrepo"
run_gp bootstrap --src "$PRISTINE" --mode clean --scope core --force >/dev/null
if git -C "$T/gitrepo" log --format=%B | grep -q 'Target: experimental/vesa'; then bad "core scope committed experimental"; else ok "--scope core omits experimental"; fi

# bootstrap default (scope=all): vesa.patch is committed and round-trips.
rm -rf "$T/gitrepo"
run_gp bootstrap --src "$PRISTINE" --mode clean --force >/dev/null
if git -C "$T/gitrepo" log --format=%B | grep -q 'Target: experimental/vesa'; then ok "default scope=all includes experimental"; else bad "default did not include experimental"; fi
rm -f "$PR"/patches/common/*.patch "$PR"/experimental/vesa/*.patch
run_gp generate --check >/dev/null
[ -f "$PR/experimental/vesa/vesa.patch" ] && ok "default generates experimental patch" || bad "default did not generate vesa.patch"

echo; echo "########## TEST F: frozen file (patched then deleted) ##########"
# A patch modifies foo.c AND qux.c; the build then DELETES qux.c. qux.c must be
# carried verbatim (not reverse-applied, not regenerated from git).
PRf="$T/prf"; mkdir -p "$PRf/patches/common" "$PRf/patches/minnt"
PRI3="$T/pri3/private"; mkdir -p "$PRI3/mvdm/f"
printf 'A\nB\nC\n' > "$PRI3/mvdm/f/foo.c"
printf 'X\nY\nZ\n' > "$PRI3/mvdm/f/qux.c"
w=$(mktemp -d)
printf 'A\nBB\nC\n' > "$w/foo2"; printf 'X\nYY\nZ\n' > "$w/qux2"
{
  printf -- '--- NT4\\private\\mvdm\\f\\foo.c\n+++ nt\\private\\mvdm\\f\\foo.c\n'; diff --normal "$PRI3/mvdm/f/foo.c" "$w/foo2" || true
  printf -- '--- NT4\\private\\mvdm\\f\\qux.c\n+++ nt\\private\\mvdm\\f\\qux.c\n'; diff --normal "$PRI3/mvdm/f/qux.c" "$w/qux2" || true
} > "$PRf/patches/common/p1.patch"
golden_p1=$(cat "$PRf/patches/common/p1.patch")
# Build the patched tree, then delete qux.c (simulating patch.cmd's cleanup).
cp -r "$T/pri3" "$T/pat3"
apply_to "$T/pat3/private" "$PRf/patches/common/p1.patch"
rm "$T/pat3/private/mvdm/f/qux.c"
run_gpf() { GP_PATCHROOT="$PRf" GP_GITREPO="$T/repo3" bash "$GP" "$@"; }
boot_out=$(run_gpf bootstrap --src "$T/pat3/private" --mode patched --force 2>&1)
echo "$boot_out" | grep -q 'frozen.*qux.c' && ok "qux.c detected as frozen" || { echo "$boot_out"|sed 's/^/    /'; bad "qux.c not flagged frozen"; }
# base must contain foo.c (reverted) but not qux.c
b3=$(git -C "$T/repo3" rev-list --max-parents=0 HEAD)
git -C "$T/repo3" cat-file -e "$b3:mvdm/f/qux.c" 2>/dev/null && bad "frozen qux.c leaked into git" || ok "frozen qux.c kept out of git"
rm -f "$PRf"/patches/common/p1.patch
run_gpf generate --check >/dev/null
if [ "$(cat "$PRf/patches/common/p1.patch")" = "$golden_p1" ]; then ok "frozen patch regenerated byte-identical (foo.c from git + qux.c verbatim)"; else
  diff <(printf '%s' "$golden_p1") "$PRf/patches/common/p1.patch" | sed 's/^/    /'; bad "frozen patch differs"
fi

echo; echo "########## TEST G: clobbered file auto-frozen ##########"
# A patch modifies foo.c and gizmo.c; the build then OVERWRITES gizmo.c with
# unrelated content (like haxm's minnt\v86 overlay). gizmo.c is present but won't
# reverse -> must be auto-frozen and carried verbatim.
PRg="$T/prg"; mkdir -p "$PRg/patches/common" "$PRg/patches/minnt"
PRI4="$T/pri4/private"; mkdir -p "$PRI4/mvdm/g"
printf 'A\nB\nC\n' > "$PRI4/mvdm/g/foo.c"
printf 'X\nY\nZ\n' > "$PRI4/mvdm/g/gizmo.c"
w=$(mktemp -d); printf 'A\nBB\nC\n' > "$w/f2"; printf 'X\nYY\nZ\n' > "$w/g2"
{
  printf -- '--- NT4\\private\\mvdm\\g\\foo.c\n+++ nt\\private\\mvdm\\g\\foo.c\n';   diff --normal "$PRI4/mvdm/g/foo.c" "$w/f2" || true
  printf -- '--- NT4\\private\\mvdm\\g\\gizmo.c\n+++ nt\\private\\mvdm\\g\\gizmo.c\n'; diff --normal "$PRI4/mvdm/g/gizmo.c" "$w/g2" || true
} > "$PRg/patches/common/q1.patch"
golden_q1=$(cat "$PRg/patches/common/q1.patch")
cp -r "$T/pri4" "$T/pat4"
apply_to "$T/pat4/private" "$PRg/patches/common/q1.patch"
printf 'OVERLAY\nCONTENT\n' > "$T/pat4/private/mvdm/g/gizmo.c"     # clobber, post-patch
run_gpg() { GP_PATCHROOT="$PRg" GP_GITREPO="$T/repo4" bash "$GP" "$@"; }
g_out=$(run_gpg bootstrap --src "$T/pat4/private" --mode patched --force 2>&1)
echo "$g_out" | grep -q 'froze.*gizmo.c' && ok "clobbered gizmo.c auto-frozen" || { echo "$g_out"|sed 's/^/    /'; bad "gizmo.c not auto-frozen"; }
rm -f "$PRg"/patches/common/q1.patch
run_gpg generate --check >/dev/null
[ "$(cat "$PRg/patches/common/q1.patch")" = "$golden_q1" ] && ok "clobber patch byte-identical (foo from git + gizmo verbatim)" || bad "clobber patch differs"

echo; echo "########## TEST H: full-stack reverse lets --scope core work under an experimental patch ##########"
# A core patch and an experimental patch both touch shared.c (experimental on
# top). --scope core must still reverse the WHOLE stack to reach base, then
# replay only the core patch.
PRh="$T/prh"; mkdir -p "$PRh/patches/common" "$PRh/patches/minnt" "$PRh/experimental/vesa"
PRI5="$T/pri5/private"; mkdir -p "$PRI5/mvdm/s"
printf 'L1\nL2\nL3\nL4\nL5\n' > "$PRI5/mvdm/s/shared.c"
w=$(mktemp -d)
printf 'L1\nL2X\nL3\nL4\nL5\n' > "$w/afterpc"
printf 'L1\nL2X\nL3\nL4Y\nL5\n' > "$w/afterpe"
{ printf -- '--- NT4\\private\\mvdm\\s\\shared.c\n+++ nt\\private\\mvdm\\s\\shared.c\n'; diff --normal "$PRI5/mvdm/s/shared.c" "$w/afterpc" || true; } > "$PRh/patches/common/pc.patch"
{ printf -- '--- NT4\\private\\mvdm\\s\\shared.c\n+++ nt\\private\\mvdm\\s\\shared.c\n'; diff --normal "$w/afterpc" "$w/afterpe" || true; } > "$PRh/experimental/vesa/pe.patch"
golden_pc=$(cat "$PRh/patches/common/pc.patch")
cp -r "$T/pri5" "$T/pat5"
apply_to "$T/pat5/private" "$PRh/patches/common/pc.patch"
apply_to "$T/pat5/private" "$PRh/experimental/vesa/pe.patch"
run_gph() { GP_PATCHROOT="$PRh" GP_GITREPO="$T/repo5" bash "$GP" "$@"; }
if run_gph bootstrap --src "$T/pat5/private" --mode patched --scope core --force >/dev/null 2>&1; then
  ok "core bootstrap succeeds despite experimental patch on top"
else bad "core bootstrap failed under experimental patch"; fi
# Only the core patch is committed; experimental pe is peeled off, not replayed.
git -C "$T/repo5" log --format=%B | grep -q 'Target: experimental' && bad "core scope committed experimental" || ok "experimental peeled but not committed"
rm -f "$PRh"/patches/common/pc.patch
run_gph generate --check >/dev/null
[ "$(cat "$PRh/patches/common/pc.patch")" = "$golden_pc" ] && ok "core patch byte-identical after full-stack reverse" || bad "core patch differs"

echo; echo "########## TEST I: same file in two segments of one patch ##########"
# wow32.patch lists wudlg.h as two separate --- segments. The regenerated patch
# must consolidate them into one (git captures all of a file's changes at once)
# and still round-trip.
PRi="$T/pri_i"; mkdir -p "$PRi/patches/common" "$PRi/patches/minnt"
PRI6="$T/pri6/private"; mkdir -p "$PRI6/mvdm/m"
printf 'L1\nL2\nL3\nL4\nL5\nL6\nL7\nL8\nL9\nL10\n' > "$PRI6/mvdm/m/two.c"
{
  printf -- '--- NT4\\private\\mvdm\\m\\two.c\n+++ nt\\private\\mvdm\\m\\two.c\n2c2\n< L2\n---\n> L2X\n'
  printf -- '--- NT4\\private\\mvdm\\m\\two.c\n+++ nt\\private\\mvdm\\m\\two.c\n8c8\n< L8\n---\n> L8X\n'
} > "$PRi/patches/common/two.patch"
run_gpi() { GP_PATCHROOT="$PRi" GP_GITREPO="$T/repo6" bash "$GP" "$@"; }
run_gpi bootstrap --src "$PRI6" --mode clean --force >/dev/null
rm -f "$PRi"/patches/common/two.patch
run_gpi generate --check >/dev/null && ok "two-segment patch round-trips (verify OK)" || bad "two-segment patch failed verify"
hdrs=$(grep -c '^--- ' "$PRi/patches/common/two.patch")
[ "$hdrs" = 1 ] && ok "two segments consolidated into one ($hdrs header)" || bad "expected 1 header, got $hdrs"
# and the consolidated patch carries both changes
grep -q 'L2X' "$PRi/patches/common/two.patch" && grep -q 'L8X' "$PRi/patches/common/two.patch" && ok "both edits present" || bad "lost an edit"

echo; echo "########## TEST J: add-source folds a not-yet-patched file into base ##########"
PRj="$T/prj"; mkdir -p "$PRj/patches/common" "$PRj/patches/minnt"
SRCj="$T/srcj/private"; mkdir -p "$SRCj/mvdm/n"
printf 'p\nq\nr\n' > "$SRCj/mvdm/n/old.c"                 # already-patched file
printf 'K1\nK2\nK3\n' > "$SRCj/mvdm/n/fresh.c"            # NOT yet patched
printf -- '--- NT4\\private\\mvdm\\n\\old.c\n+++ nt\\private\\mvdm\\n\\old.c\n1c1\n< p\n---\n> P\n' > "$PRj/patches/common/old.patch"
run_gpj() { GP_PATCHROOT="$PRj" GP_GITREPO="$T/repoj" bash "$GP" "$@"; }
run_gpj bootstrap --src "$SRCj" --mode clean --force >/dev/null
git -C "$T/repoj" cat-file -e "HEAD:mvdm/n/fresh.c" 2>/dev/null && bad "fresh.c unexpectedly present" || ok "fresh.c absent before add-source"
run_gpj add-source --src "$SRCj" "mvdm/n/fresh.c" >/dev/null 2>&1
basej=$(git -C "$T/repoj" rev-list --max-parents=0 HEAD)
if git -C "$T/repoj" cat-file -e "$basej:mvdm/n/fresh.c" 2>/dev/null; then ok "fresh.c folded into base commit"; else bad "fresh.c not in base"; fi
git -C "$T/repoj" log --format=%B | grep -q '^fixup!' && bad "leftover fixup! commit" || ok "no leftover fixup commit"
( cd "$T/repoj"
  printf 'K1\nK2X\nK3\n' > mvdm/n/fresh.c
  git add mvdm/n/fresh.c
  git commit -q -F - <<EOF
common/fresh

Target: patches/common/fresh.patch
Repo: common
Patchset: fresh
EOF
)
run_gpj generate --check >/dev/null && ok "new patch on added file round-trips" || bad "generate/verify failed"
grep -q 'K2X' "$PRj/patches/common/fresh.patch" 2>/dev/null && ok "fresh.patch contains the edit" || bad "fresh.patch missing edit"
( cd "$T/repoj"; printf 'dirty\n' >> mvdm/n/fresh.c )
run_gpj add-source --src "$SRCj" "mvdm/n/old.c" >/dev/null 2>&1 && bad "add-source ran on dirty tree" || ok "add-source refuses dirty tree"
( cd "$T/repoj"; git checkout -q -- mvdm/n/fresh.c )

echo; echo "########## TEST J2: add-source normalises EOL to tree convention (CRLF tree) ##########"
# Real-world case: existing tree is CRLF (NT source). User adds a new source file
# whose bytes are LF (dropped in from git-clone, dos2unix, etc). Without EOL
# normalisation in add-source, the base blob is LF, the user's Windows editor
# saves the edit as CRLF, and generate emits a whole-file rewrite patch.
PRj2="$T/prj2"; mkdir -p "$PRj2/patches/common" "$PRj2/patches/minnt"
SRCj2="$T/srcj2/private"; mkdir -p "$SRCj2/mvdm/n"
# Tree is CRLF (like real NT source):
printf 'p\r\nq\r\nr\r\n' > "$SRCj2/mvdm/n/old.c"
# ...but the new file the user is adding is LF:
printf 'K1\nK2\nK3\nK4\nK5\n' > "$SRCj2/mvdm/n/fresh.c"
# CRLF patch header + hunk to match the CRLF tree.
{ printf -- '--- NT4\\private\\mvdm\\n\\old.c\r\n+++ nt\\private\\mvdm\\n\\old.c\r\n1c1\r\n< p\r\n---\r\n> P\r\n'; } > "$PRj2/patches/common/old.patch"
run_gpj2() { GP_PATCHROOT="$PRj2" GP_GITREPO="$T/repoj2" bash "$GP" "$@"; }
run_gpj2 bootstrap --src "$SRCj2" --mode clean --force >/dev/null
# fresh.c is LF in $SRC, but add-source must import it as CRLF (tree convention).
run_gpj2 add-source --src "$SRCj2" "mvdm/n/fresh.c" >/dev/null 2>&1
basej2=$(git -C "$T/repoj2" rev-list --max-parents=0 HEAD)
if git -C "$T/repoj2" show "$basej2:mvdm/n/fresh.c" | grep -q $'\r'; then
  ok "add-source normalised LF import to CRLF (matching tree)"
else
  bad "add-source imported LF file into CRLF tree without normalising"
fi
# Now simulate the user editing the file on Windows (CRLF preserved) and
# generating: only the changed line must appear, not a whole-file rewrite.
( cd "$T/repoj2"
  printf 'K1\r\nK2X\r\nK3\r\nK4\r\nK5\r\n' > mvdm/n/fresh.c
  git add mvdm/n/fresh.c
  git commit -q -F - <<EOF
common/fresh

Target: patches/common/fresh.patch
Repo: common
Patchset: fresh
EOF
)
run_gpj2 generate --check >/dev/null && ok "CRLF edit on LF-imported add-source round-trips" || bad "generate failed after EOL-normalised add-source"
# Patch must be a targeted one-line change, NOT delete-all + re-add-all.
del_cnt=$(grep -c '^< '  "$PRj2/patches/common/fresh.patch" 2>/dev/null || echo 0)
add_cnt=$(grep -c '^> '  "$PRj2/patches/common/fresh.patch" 2>/dev/null || echo 0)
if [ "$del_cnt" = 1 ] && [ "$add_cnt" = 1 ]; then
  ok "fresh.patch has exactly one changed line (no whole-file rewrite)"
else
  bad "fresh.patch has $del_cnt deletions + $add_cnt additions (expected 1+1)"
fi

echo; echo "########## TEST K: scope=all keeps core + experimental consistent on a shared file ##########"
# A core patch (pc) and an experimental patch (pe) edit the SAME file, pe after
# pc. With --scope all both are managed, so re-flowing pc (inserting a line)
# automatically keeps pe's regenerated patch correct.
PRk="$T/prk"; mkdir -p "$PRk/patches/common" "$PRk/patches/minnt" "$PRk/experimental/vesa"
PRI7="$T/pri7/private"; mkdir -p "$PRI7/mvdm/s"
printf 'L1\nL2\nL3\nL4\nL5\nL6\n' > "$PRI7/mvdm/s/shared.c"
w=$(mktemp -d)
printf 'L1\nL2X\nL3\nL4\nL5\nL6\n'  > "$w/apc"          # after pc (L2 -> L2X)
printf 'L1\nL2X\nL3\nL4\nL5Y\nL6\n' > "$w/ape"          # after pe (L5 -> L5Y)
{ printf -- '--- NT4\\private\\mvdm\\s\\shared.c\n+++ nt\\private\\mvdm\\s\\shared.c\n'; diff --normal "$PRI7/mvdm/s/shared.c" "$w/apc" || true; } > "$PRk/patches/common/pc.patch"
{ printf -- '--- NT4\\private\\mvdm\\s\\shared.c\n+++ nt\\private\\mvdm\\s\\shared.c\n'; diff --normal "$w/apc" "$w/ape" || true; } > "$PRk/experimental/vesa/pe.patch"
cp -r "$T/pri7" "$T/pat7"
apply_to "$T/pat7/private" "$PRk/patches/common/pc.patch"
apply_to "$T/pat7/private" "$PRk/experimental/vesa/pe.patch"
run_gpk() { GP_PATCHROOT="$PRk" GP_GITREPO="$T/repo7" bash "$GP" "$@"; }
# default scope is now 'all' -> both managed
run_gpk bootstrap --src "$T/pat7/private" --mode patched --force >/dev/null
git -C "$T/repo7" log --format=%B | grep -q 'Target: experimental/vesa/pe.patch' && ok "experimental patch managed by default (scope=all)" || bad "experimental not managed by default"
run_gpk generate --check >/dev/null && ok "full set (core+experimental) round-trips" || bad "initial generate failed"
# Now re-flow pc: insert a line near the top, folded into the pc commit.
pcsha=$(git -C "$T/repo7" log --format=%H --grep='^Patchset: pc$' -1)
( cd "$T/repo7"
  sed -i '1a INSERTED' mvdm/s/shared.c           # shifts pe's target line down
  git commit -aq --fixup="$pcsha"
  GIT_SEQUENCE_EDITOR=true GIT_EDITOR=true git rebase -i --autosquash --root >/dev/null 2>&1
)
# pe must still round-trip (its regenerated line numbers re-flowed automatically)
if run_gpk generate --check >/dev/null 2>&1; then ok "after editing pc, pe re-flowed and whole set still round-trips"; else bad "editing core broke experimental (inconsistent set)"; fi
grep -q 'INSERTED' "$PRk/patches/common/pc.patch" && ok "pc.patch carries the new line" || bad "pc.patch missing new line"

echo; echo "########## TEST L: outside-tree file (path with '../') is frozen and round-trips ##########"
# Some patches (e.g. monitor.patch's NT4\private\..\public\sdk\inc\nt_vdd.h)
# reference a file OUTSIDE the -p2 root via '../'. cp+git can't track it, so
# gitpatch should auto-freeze the path and lift its hunk verbatim.
PRl="$T/prl"; mkdir -p "$PRl/patches/minnt"
SRCl="$T/srcl/private"; mkdir -p "$SRCl/mvdm/n" "$SRCl/../public/inc"
printf 'inside\ncontent\n' > "$SRCl/mvdm/n/local.c"
printf 'shared\nheader\n'  > "$SRCl/../public/inc/nt_vdd.h"
{
  printf -- '--- NT4\\private\\mvdm\\n\\local.c\n+++ nt\\private\\mvdm\\n\\local.c\n'
  printf '2c2\n< content\n---\n> CONTENT\n'
  printf -- '--- NT4\\private\\..\\public\\inc\\nt_vdd.h\n+++ nt\\private\\..\\public\\inc\\nt_vdd.h\n'
  printf '2c2\n< header\n---\n> HEADER\n'
} > "$PRl/patches/minnt/outside.patch"
run_gpl() { GP_PATCHROOT="$PRl" GP_GITREPO="$T/repol" bash "$GP" "$@"; }
_out_l=$(run_gpl bootstrap --src "$SRCl" --mode clean --force 2>&1)
printf '%s\n' "$_out_l" | grep -q 'outside-tree file' && ok "outside-tree file detected and frozen" || bad "outside-tree not reported"
git -C "$T/repol" ls-files | grep -q 'nt_vdd.h' && bad "outside-tree file leaked into git" || ok "outside-tree file kept out of git"
run_gpl generate --check >/dev/null && ok "outside.patch round-trips (verify OK)" || bad "outside.patch failed to round-trip"
grep -q 'nt_vdd.h' "$PRl/patches/minnt/outside.patch" && ok "regenerated patch retains nt_vdd.h hunk" || bad "regenerated patch dropped nt_vdd.h hunk"
grep -q 'HEADER' "$PRl/patches/minnt/outside.patch" && ok "verbatim hunk content preserved" || bad "verbatim hunk content lost"

echo; echo "########## TEST M: bootstrap enforces uniform EOL across the git history ##########"
# Real-world case: pristine source is CRLF but util/patch.exe (or GNU patch,
# depending on tool) writes forward-applied files at a different EOL. Without
# a check-in-time normalisation, `git show <patch-commit>` shows every line
# removed as LF and re-added as CRLF -- the git-native diff is unreadable
# even though the regenerated .patch happens to come out fine.
PRm="$T/prm"; mkdir -p "$PRm/patches/common" "$PRm/patches/minnt"
SRCm="$T/srcm/private"; mkdir -p "$SRCm/mvdm/m"
# Pristine tree: MIXED EOL -- one file CRLF, one file LF. That models the
# real NT source (nearly all CRLF, but occasional Unix-touched files).
printf 'A1\r\nA2\r\nA3\r\nA4\r\n' > "$SRCm/mvdm/m/a.c"      # CRLF
printf 'B1\nB2\nB3\nB4\n'         > "$SRCm/mvdm/m/b.c"      # LF (the troublemaker)
# CRLF patch that edits one line in each file.
{
  printf -- '--- NT4\\private\\mvdm\\m\\a.c\r\n+++ nt\\private\\mvdm\\m\\a.c\r\n2c2\r\n< A2\r\n---\r\n> A2X\r\n'
  printf -- '--- NT4\\private\\mvdm\\m\\b.c\r\n+++ nt\\private\\mvdm\\m\\b.c\r\n2c2\r\n< B2\r\n---\r\n> B2X\r\n'
} > "$PRm/patches/common/mixed.patch"
run_gpm() { GP_PATCHROOT="$PRm" GP_GITREPO="$T/repom" bash "$GP" "$@"; }
run_gpm bootstrap --src "$SRCm" --mode clean --force >/dev/null
# Majority (2 files, one CRLF one LF -> tie -> defaults crlf). Both blobs
# in the base commit must be CRLF -- the LF file was normalised at check-in.
basem=$(git -C "$T/repom" rev-list --max-parents=0 HEAD)
a_cr=$(git -C "$T/repom" show "$basem:mvdm/m/a.c" | LC_ALL=C grep -c $'\r' || true)
b_cr=$(git -C "$T/repom" show "$basem:mvdm/m/b.c" | LC_ALL=C grep -c $'\r' || true)
[ "$a_cr" -ge 1 ] && [ "$b_cr" -ge 1 ] && ok "base commit stores both files as CRLF" \
  || bad "base commit EOL not uniform (a_cr=$a_cr b_cr=$b_cr)"
# The patch commit's diff vs base must be a targeted 1c1 hunk PER FILE,
# not a whole-file rewrite. That means the number of `-` lines is 1 per file,
# not the file's total line count.
head=$(git -C "$T/repom" rev-parse HEAD)
diff_out=$(git -C "$T/repom" diff "$basem" "$head" -- mvdm/m/b.c)
dels=$(printf '%s\n' "$diff_out" | LC_ALL=C grep -c '^-[^-]' || true)
adds=$(printf '%s\n' "$diff_out" | LC_ALL=C grep -c '^+[^+]' || true)
if [ "$dels" = 1 ] && [ "$adds" = 1 ]; then
  ok "git diff base..HEAD for LF-pristine file is 1-line change (uniform EOL held)"
else
  bad "git diff base..HEAD shows whole-file rewrite for b.c (dels=$dels adds=$adds); check-in EOL normalisation regressed"
fi
# And regeneration must still round-trip.
run_gpm generate --check >/dev/null && ok "mixed-EOL pristine still round-trips" || bad "generate/verify failed"

echo; echo "########## TEST N: reflow re-orders a misplaced new patch into its tier ##########"
# yoda.c is patched by patches/minnt/pn.patch AND by experimental/vesa/pv.patch.
# User then adds a new patches/minnt/qnew.patch (editing another region of yoda.c)
# but commits it at HEAD, i.e. AFTER pv. Without reflow, its diff would be
# against pv's state -- misapplies at autobuild time (pv hasn't run yet at the
# minnt tier). After reflow the new commit sits between pn and pv, and pv
# re-generates against the new state so line numbers match.
PRn="$T/prn"; mkdir -p "$PRn/patches/common" "$PRn/patches/minnt" "$PRn/experimental/vesa"
PRI8="$T/pri8/private"; mkdir -p "$PRI8/mvdm/y"
# 12 lines so pn and pv can edit disjoint regions.
printf 'L01\nL02\nL03\nL04\nL05\nL06\nL07\nL08\nL09\nL10\nL11\nL12\n' > "$PRI8/mvdm/y/yoda.c"
# pn: edits line 2 (early region).
{ printf -- '--- NT4\\private\\mvdm\\y\\yoda.c\n+++ nt\\private\\mvdm\\y\\yoda.c\n2c2\n< L02\n---\n> L02_pn\n'; } > "$PRn/patches/minnt/pn.patch"
# pv: edits line 11 (late region -- doesn't overlap pn's context).
{ printf -- '--- NT4\\private\\mvdm\\y\\yoda.c\n+++ nt\\private\\mvdm\\y\\yoda.c\n11c11\n< L11\n---\n> L11_pv\n'; } > "$PRn/experimental/vesa/pv.patch"
run_gpn() { GP_PATCHROOT="$PRn" GP_GITREPO="$T/repon" bash "$GP" "$@"; }
run_gpn bootstrap --src "$PRI8" --mode clean --force >/dev/null
# Sanity: history is base -> pn -> pv.
initial=$(git -C "$T/repon" log --format='%s' | tac | paste -sd'|')
case "$initial" in *"minnt/pn"*"vesa/pv"*) ok "initial history: pn before pv" ;;
  *) bad "initial history not as expected: $initial" ;; esac
# Now the user makes an EDIT (line 5) at HEAD and commits it as a NEW minnt patch.
( cd "$T/repon"
  sed -i '5s/L05/L05_new/' mvdm/y/yoda.c
  git add mvdm/y/yoda.c
  git commit -q -F - <<EOF
minnt/qnew

Target: patches/minnt/qnew.patch
Repo: minnt
Patchset: qnew
EOF
)
qnewsha=$(git -C "$T/repon" rev-parse HEAD)
# Before reflow: qnew is AFTER pv in history -- wrong.
pre=$(git -C "$T/repon" show -s --format=%B HEAD | sed -n 's/^Repo: //p' | head -1 | tr -d '\r ')
[ "$pre" = "minnt" ] && ok "new commit landed at HEAD (as expected before reflow)" || bad "unexpected HEAD trailer: $pre"
# Also: the new .patch would exist but generate now sees qnew AFTER pv --
# add the file first so the generate loop knows about it.
touch "$PRn/patches/minnt/qnew.patch"
# Reflow: qnew is Repo: minnt, should move to sit between pn and pv.
run_gpn reflow >/dev/null 2>&1 || bad "reflow reported failure (unexpected)"
after=$(git -C "$T/repon" log --format='%s' | tac | paste -sd'|')
case "$after" in *"minnt/pn"*"minnt/qnew"*"vesa/pv"*)
  ok "after reflow: pn -> qnew -> pv (canonical tier order)" ;;
  *) bad "reflow did not produce expected order: $after" ;;
esac
# Regenerate: pv's regenerated patch must now target line 11 in the state that
# already has L02_pn and L05_new applied (still line 11, since edits are above).
# And qnew's patch must be a 1-line change at line 5.
run_gpn generate --check >/dev/null && ok "generate --check succeeds after reflow" || bad "generate failed after reflow"
qnew_hunks=$(grep -c '^[0-9]' "$PRn/patches/minnt/qnew.patch" 2>/dev/null || true)
[ "$qnew_hunks" = 1 ] && ok "qnew.patch is a single-hunk change" || bad "qnew.patch has $qnew_hunks hunks (expected 1)"

# Verifying the ordering-mattered aspect: apply the regenerated patch set to a
# fresh pristine and diff vs the git HEAD.
run_gpn generate --check >/dev/null && ok "full re-verify OK after reflow" || bad "verify failed after reflow"

# Idempotency: a second reflow is a no-op.
_out=$(run_gpn reflow 2>&1)
printf '%s\n' "$_out" | grep -q 'already in canonical' && ok "reflow is idempotent" || bad "reflow was not idempotent: $_out"

# --eol crlf forces CRLF even when the whole pristine tree is LF.
PRm2="$T/prm2"; mkdir -p "$PRm2/patches/common" "$PRm2/patches/minnt"
SRCm2="$T/srcm2/private"; mkdir -p "$SRCm2/mvdm/m"
printf 'X1\nX2\nX3\n' > "$SRCm2/mvdm/m/lf.c"                # ALL-LF pristine
printf -- '--- NT4\\private\\mvdm\\m\\lf.c\n+++ nt\\private\\mvdm\\m\\lf.c\n1c1\n< X1\n---\n> X1Y\n' > "$PRm2/patches/common/lf.patch"
GP_PATCHROOT="$PRm2" GP_GITREPO="$T/repom2" bash "$GP" bootstrap --src "$SRCm2" --mode clean --eol crlf --force >/dev/null
basem2=$(git -C "$T/repom2" rev-list --max-parents=0 HEAD)
n_cr=$(git -C "$T/repom2" show "$basem2:mvdm/m/lf.c" | LC_ALL=C grep -c $'\r' || true)
[ "$n_cr" -ge 1 ] && ok "--eol crlf forces CRLF on an all-LF pristine tree" \
  || bad "--eol crlf did NOT force CRLF (n_cr=$n_cr)"

echo; echo "########## TEST O: reflow groups same-Target commits contiguously ##########"
# Real-world case: an experimental tier has TWO patch files (foo.patch and
# bar.patch). User makes a NEW commit that also targets foo.patch, but commits
# it at HEAD. Without Target-rank sorting, reflow would put it after bar.patch
# (both are the same tier, N sorts later by position); generate would then
# flush foo.patch twice, and the SECOND flush would overwrite the first.
# The regenerated foo.patch would only contain N's diff, not the original.
PRo="$T/pro"; mkdir -p "$PRo/patches/common" "$PRo/patches/minnt" "$PRo/experimental/exp"
PRIo="$T/prio/private"; mkdir -p "$PRIo/mvdm/e"
# 20-line file so foo and bar can edit non-overlapping regions.
{ for i in $(seq -f '%02g' 1 20); do echo "L$i"; done; } > "$PRIo/mvdm/e/x.c"
# Two experimental patches, both in "exp" tier: foo edits early, bar edits late.
{ printf -- '--- NT4\\private\\mvdm\\e\\x.c\n+++ nt\\private\\mvdm\\e\\x.c\n2c2\n< L02\n---\n> L02_foo\n'; } > "$PRo/experimental/exp/foo.patch"
{ printf -- '--- NT4\\private\\mvdm\\e\\x.c\n+++ nt\\private\\mvdm\\e\\x.c\n18c18\n< L18\n---\n> L18_bar\n'; } > "$PRo/experimental/exp/bar.patch"
# Register the tier in a monkeypatched order(). Easiest: put both patches under
# experimental/vesa where order() already handles them.
mv "$PRo/experimental/exp" "$PRo/experimental/vesa"
run_gpo() { GP_PATCHROOT="$PRo" GP_GITREPO="$T/repoo" bash "$GP" "$@"; }
run_gpo bootstrap --src "$PRIo" --mode clean --force >/dev/null
# order() emits vesa entries alphabetically -> bar.patch (bar), foo.patch (foo).
# Because bar's edit is at line 18 and foo's at line 2, apply order is bar then foo
# (matches bootstrap alphabetical). Sanity: two vesa commits exist.
n_vesa=$(git -C "$T/repoo" log --format=%B | grep -c '^Repo: vesa$' || true)
[ "$n_vesa" = 2 ] && ok "bootstrap produced 2 vesa commits (bar + foo)" || bad "unexpected vesa commit count: $n_vesa"
# User now makes a NEW commit that also edits x.c line 4, targeting foo.patch.
( cd "$T/repoo"
  sed -i '4s/L04/L04_N/' mvdm/e/x.c
  git add mvdm/e/x.c
  git commit -q -F - <<EOF
vesa/foo (extra edit)

Target: experimental/vesa/foo.patch
Repo: vesa
Patchset: foo
EOF
)
# Reflow: should place N adjacent to the original foo commit (same Target).
run_gpo reflow >/dev/null 2>&1 || bad "reflow returned non-zero"
# Verify: the two foo-targeted commits are now consecutive in git history.
targets_seq=$(git -C "$T/repoo" log --format=%B | grep -E '^Target:' | tac)
consec=$(printf '%s\n' "$targets_seq" | awk '
  /experimental\/vesa\/foo.patch$/ { c++; if (c==2 && prev==1) { print "OK"; exit } prev=1; next }
  { prev=0 }
  END { if (c!=2) print "count="c }
')
[ "$consec" = "OK" ] && ok "same-Target commits are now consecutive after reflow" \
  || bad "same-Target commits not consecutive: sequence was: $targets_seq"
# generate --check: must produce a foo.patch that contains BOTH the original
# edit (L02 -> L02_foo) AND the new one (L04 -> L04_N). Without the fix, only
# the newer one would land in foo.patch (last-write-wins overwrite).
run_gpo generate --check >/dev/null && ok "generate --check succeeds with two commits sharing a Target" || bad "generate/verify failed"
grep -q 'L02_foo' "$PRo/experimental/vesa/foo.patch" && ok "foo.patch retained original edit (L02_foo)" || bad "foo.patch LOST original edit (last-write-wins overwrite regressed)"
grep -q 'L04_N' "$PRo/experimental/vesa/foo.patch" && ok "foo.patch contains new edit (L04_N)" || bad "foo.patch missing new edit"

# ===========================================================================
echo; echo "########## TEST P: stage/scratch runs patch.cmd's prep steps ##########"
# experimental/cvidc-new is the case no --mode clean can ever satisfy: its
# patch.cmd materialises base\cvidcnew by copying the ALREADY PATCHED cvidc
# headers, and only then does cvidc-new.patch edit them. Reproduce that shape:
# a core patch edits cvidc\evid_c.h, the module patch edits cvidcnew\evid_c.h
# with the post-core content as context. Also give the module patch a UTF-8
# BOM, which used to hide its first file segment from every awk parser.
PRp="$T/prp"; PRIp="$T/prip/private"
mkdir -p "$PRp/patches/common" "$PRp/patches/minnt" \
         "$PRp/experimental/cvidc-new/src" \
         "$PRIp/mvdm/softpc.new/base/cvidc" "$PRIp/mvdm/softpc.new/obj.vdm"
{ for i in $(seq -f '%02g' 1 12); do echo "E$i"; done; } > "$PRIp/mvdm/softpc.new/base/cvidc/evid_c.h"
cp "$PRIp/mvdm/softpc.new/base/cvidc/evid_c.h" "$PRIp/mvdm/softpc.new/base/cvidc/evidfunc.h"
# Marker file for the "xcopy src" half of the prep, and the obj.vdm sed target.
echo "/* from experimental/cvidc-new/src */" > "$PRp/experimental/cvidc-new/src/sevid000.c"
printf 'SOURCES=..\\cvidc\\x.c\n' > "$PRIp/mvdm/softpc.new/obj.vdm/sources.inc"   # also marks REPO=minnt

# core patch: cvidc\evid_c.h  E03 -> E03_core
cp "$PRIp/mvdm/softpc.new/base/cvidc/evid_c.h" "$T/p_old"; cp "$T/p_old" "$T/p_new"
sed -i '3s/E03/E03_core/' "$T/p_new"
{ mkhdr mvdm/softpc.new/base/cvidc/evid_c.h; diff --normal "$T/p_old" "$T/p_new" || true; } \
  > "$PRp/patches/common/core.patch"
# module patch: cvidcnew\evid_c.h  E09 -> E09_mod, on top of the core edit.
cp "$T/p_new" "$T/p_old2"; cp "$T/p_old2" "$T/p_new2"
sed -i '9s/E09/E09_mod/' "$T/p_new2"
{ printf '\xef\xbb\xbf'
  mkhdr mvdm/softpc.new/base/cvidcnew/evid_c.h; diff --normal "$T/p_old2" "$T/p_new2" || true
} > "$PRp/experimental/cvidc-new/cvidc-new.patch"

run_gpp() { GP_PATCHROOT="$PRp" GP_GITREPO="$T/repop" bash "$GP" "$@"; }

# order() must see the BOM'd patch's file at all.
run_gpp files | grep -q 'cvidcnew/evid_c.h' \
  && ok "BOM'd patch header is parsed (cvidcnew/evid_c.h listed)" \
  || bad "UTF-8 BOM still hides the first file segment from files_in_patch"

run_gpp stage --src "$PRIp" --dest "$T/stagedp" --force >/dev/null 2>&1 \
  || bad "stage returned non-zero"
ST="$T/stagedp/mvdm/softpc.new"
[ -f "$ST/base/cvidcnew/sevid000.c" ] \
  && ok "stage xcopied experimental/cvidc-new/src into base\\cvidcnew" \
  || bad "stage did not create base\\cvidcnew from the module src tree"
grep -q 'E03_core' "$ST/base/cvidcnew/evid_c.h" \
  && ok "cvidcnew was seeded from the PATCHED cvidc (core edit present)" \
  || bad "cvidcnew\\evid_c.h lacks the core patch's edit (copied too early?)"
grep -q 'E09_mod' "$ST/base/cvidcnew/evid_c.h" \
  && ok "module patch applied on top inside cvidcnew" \
  || bad "cvidc-new.patch did not apply in the staged tree"
grep -q 'cvidcnew' "$ST/obj.vdm/sources.inc" \
  && ok "obj.vdm sources.inc rewritten to cvidcnew (patch.cmd's sed)" \
  || bad "the \\cvidc\\ -> \\cvidcnew\\ sed did not run"

# The point of it all: bootstrap straight off the clean tree.
run_gpp bootstrap --src "$PRIp" --mode scratch --force >/dev/null 2>&1 \
  || bad "bootstrap --mode scratch failed on a clean tree"
run_gpp generate --check >/dev/null 2>&1 \
  && ok "scratch bootstrap round-trips (generate --check OK)" \
  || bad "generate/verify failed after --mode scratch"
# ...and --mode clean must still fail on the same tree, with a usable message.
clean_out=$(run_gpp bootstrap --src "$PRIp" --mode clean --force 2>&1 || true)
printf '%s' "$clean_out" | grep -q 'per-file dry run' \
  && ok "--mode clean failure now prints the per-file diagnosis" \
  || bad "no diagnosis printed for the clean-mode failure"

# ===========================================================================
echo; echo "########## TEST Q: experimental/hyperv is in the apply order ##########"
# Against the REAL patch root, if this checkout has the hyperv module.
REALPR="$(cd "$HERE/../.." && pwd)"
if [ -d "$REALPR/experimental/hyperv/minnt" ]; then
  real_order=$(GP_PATCHROOT="$REALPR" GP_REPO=minnt bash "$GP" order | cut -f2 | awk '!seen[$0]++' | paste -sd, -)
  case ",$real_order," in
    *,hyperv,*) ok "hyperv tier present in order(): $real_order" ;;
    *) bad "hyperv missing from order(): $real_order" ;;
  esac
  case "$real_order" in
    *haxm,hyperv*) ok "hyperv applies after haxm (timer.patch edits haxm's nt_timer.c)" ;;
    *) bad "hyperv is not immediately after haxm: $real_order" ;;
  esac
  # Every .patch under experimental/hyperv/minnt must be enumerated -- don't name
  # one, the set changes (build.patch was dropped when mvdm\v86\dirs became
  # DIRS= $(V86MON)).
  n_hv_disk=$(ls -1 "$REALPR"/experimental/hyperv/minnt/*.patch 2>/dev/null | wc -l | tr -d ' ')
  n_hv_ord=$(GP_PATCHROOT="$REALPR" GP_REPO=minnt bash "$GP" order | cut -f1 \
             | grep -c '^experimental/hyperv/minnt/.*\.patch$' || true)
  [ "$n_hv_disk" -gt 0 ] && [ "$n_hv_disk" = "$n_hv_ord" ] \
    && ok "all $n_hv_ord hyperv/minnt/*.patch enumerated" \
    || bad "hyperv patch count mismatch: $n_hv_disk on disk, $n_hv_ord in order()"
  # No .patch in the tree may carry a UTF-8 BOM -- util/patch.exe skips that
  # file segment silently, so the hunks never reach the build.
  bomf=""
  for f in $(GP_PATCHROOT="$REALPR" GP_REPO=minnt bash "$GP" order | cut -f4); do
    if [ "$(head -c 3 "$f" | od -An -tx1 | tr -d ' ')" = "efbbbf" ]; then bomf="$bomf ${f#$REALPR/}"; fi
  done
  [ -z "$bomf" ] && ok "no .patch file starts with a UTF-8 BOM" \
                 || bad "UTF-8 BOM found (first file segment will be skipped):$bomf"
else
  ok "skipped (no experimental/hyperv in this checkout)"
fi

echo; echo "########## TEST R: experimental/vesa order is explicit, not alphabetical ##########"
# vesa.patch introduces the banked V7/VBE support and vesa-lfb.patch builds the
# VBE 2.0 linear frame buffer on top of it, so the order is load-bearing -- and
# it is NOT alphabetical: '-' is 0x2D, '.' is 0x2E, so a glob sorts "vesa-lfb"
# FIRST and silently inverts the dependency. That fails quietly (hunks land at
# wrong offsets in v7_video.c / vga_prts.c) rather than erroring, so pin it.
# Synthetic first, so the rule stays covered in a checkout without the module.
PRv="$T/prv"; mkdir -p "$PRv/patches/common" "$PRv/patches/minnt" "$PRv/experimental/vesa"
for n in vesa vesa-lfb zz-later; do
  printf -- '--- NT4\\private\\mvdm\\v\\v.c\n+++ nt\\private\\mvdm\\v\\v.c\n1c1\n< a\n---\n> b\n' \
    > "$PRv/experimental/vesa/$n.patch"
done
v_ord=$(GP_PATCHROOT="$PRv" GP_REPO=minnt GP_SCOPE=all bash "$GP" order | cut -f3 | paste -sd, -)
[ "$v_ord" = "vesa,vesa-lfb,zz-later" ] \
  && ok "vesa order is explicit, later additions follow: $v_ord" \
  || bad "vesa order wrong (expected vesa,vesa-lfb,zz-later): $v_ord"

# ...and on the real tree, if this checkout has both.
if [ -f "$REALPR/experimental/vesa/vesa.patch" ] && [ -f "$REALPR/experimental/vesa/vesa-lfb.patch" ]; then
  real_v=$(GP_PATCHROOT="$REALPR" GP_REPO=minnt bash "$GP" order | cut -f3 \
           | grep -E '^vesa(-lfb)?$' | paste -sd, -)
  [ "$real_v" = "vesa,vesa-lfb" ] \
    && ok "real tree: vesa before vesa-lfb" \
    || bad "real vesa order wrong (expected vesa,vesa-lfb): $real_v"
fi

# vddmem runs last in patch.cmd -- nothing may be emitted after it.
if [ -d "$REALPR/experimental/vddmem" ]; then
  last_tag=$(GP_PATCHROOT="$REALPR" GP_REPO=minnt bash "$GP" order | cut -f2 | tail -1)
  [ "$last_tag" = vddmem ] \
    && ok "vddmem is the last tier in order()" \
    || bad "last tier is '$last_tag', expected vddmem"
fi

echo; echo "ALL TESTS PASSED"
