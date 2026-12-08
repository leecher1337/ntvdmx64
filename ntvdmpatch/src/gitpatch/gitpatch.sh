#!/usr/bin/env bash
#
# gitpatch.sh - maintain the NTVDM patch sets through a git working repository.
#
# The line-numbered (normal/ed-style) .patch files are fragile to maintain by
# hand because every patch encodes absolute line numbers computed against the
# state produced by all earlier patches. This tool makes git the source of
# truth: it replays the existing patches into a linear git history (one commit
# per patch), and regenerates the .patch files deterministically from that
# history. You edit code in git; line numbers become a generated artifact.
#
# Runs on Linux and on Windows under Git-for-Windows bash ("Git Bash"), which
# bundles GNU patch, diff, sed and awk. No extra install required there.
#
# Subcommands:
#   order                 Print the canonical patch apply order.
#   files                 Print every file referenced by the in-scope patches.
#   stage       --src CLEAN --dest DIR
#                         Replay patch.cmd end to end (prep file surgery AND
#                         patches) into a scratch copy of a clean tree,
#                         producing the tree an autobuild would have. "Clean"
#                         = after minnt\prepare.cmd + minnt\patch.cmd (steps
#                         3-4 of doc/minnt.txt), before ntvdmpatch\patch.cmd.
#   bootstrap   --src DIR [--mode patched|clean|scratch] [--eol crlf|lf]
#                         Build the git working repo from a source tree.
#                         --mode scratch stages first (see above), so the only
#                         inputs are the ntvdmpatch repo + a pristine tree.
#                         --eol forces a uniform EOL in every committed blob
#                         (default: sniff from pristine sources, fall back
#                         to crlf). Equivalent to GP_EOL=... in the env.
#   generate              Regenerate all .patch files from the git working repo.
#   verify                Apply the regenerated patches to base and diff vs HEAD.
#   newfiles    --src DIR List committed files absent from a pristine tree
#                         (i.e. files that must ship as-is, not as a patch).
#   add-source  --src DIR PATH...
#                         Fold a not-yet-patched source file into the base
#                         commit so it can be edited via a new .patch.
#   reflow                Re-order commits to match canonical tier order
#                         (common -> repo -> experimental). Use after
#                         committing a new patch at HEAD whose Repo: trailer
#                         belongs to an earlier tier.
#
# See README.md for the full workflow.

set -eu
export LC_ALL=C

# --- locate roots -----------------------------------------------------------
SELF_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# PATCHROOT = the ntvdmpatch directory (override with GP_PATCHROOT, used by tests)
PATCHROOT="${GP_PATCHROOT:-$(cd "$SELF_DIR/../.." && pwd)}"
# Working git repo that holds the reconstructed source history.
GITREPO="${GP_GITREPO:-$PATCHROOT/.patchsrc}"
REPO="${GP_REPO:-minnt}"          # which build repo: minnt or old-src
# PATCHBIN resolution: on git-bash / msys / cygwin, prefer the bundled
# util/patch.exe over whatever `patch` is on PATH. That is the exact binary
# the autobuild scripts use, so its CRLF handling matches end-to-end -- vs.
# a `patch` from PATH (Git-for-Windows bundles a GNU patch whose text-mode
# heuristic silently strips CRs on reverse-apply, converting a CRLF source
# tree to LF and shifting line numbers downstream). GP_PATCH overrides this.
if [ -n "${GP_PATCH:-}" ]; then
  PATCHBIN="$GP_PATCH"
else
  PATCHBIN=patch
  case "${OSTYPE:-$(uname -s 2>/dev/null)}" in
    msys*|MINGW*|MSYS*|cygwin*|CYGWIN*)
      [ -x "$PATCHROOT/util/patch.exe" ] && PATCHBIN="$PATCHROOT/util/patch.exe"
      ;;
  esac
fi
DIFFBIN="${GP_DIFF:-diff}"        # GNU diff
SEDBIN="${GP_SED:-sed}"           # GNU sed (stage replays patch.cmd's sed fixups)
# Which patch sets to manage:
#   core = patches/common + patches/<repo>  (pure -p2 applications; reverse
#          cleanly; this is where the line-number churn lives)
#   all  = core + experimental/*  (the experimental module patch.cmds do
#          post-patch file surgery -- rename/overlay -- that cannot be inverted
#          from a fully-built tree, so reverse-apply may fail there)
SCOPE="${GP_SCOPE:-all}"          # default all for introspection; bootstrap picks core

die() { echo "gitpatch: $*" >&2; exit 1; }
log() { echo "[gitpatch] $*" >&2; }

# --- helpers ----------------------------------------------------------------

# The patch files use two header conventions (no file mixes them):
#   1. "--- NT4\private\<path>" / "+++ nt\private\<path>"  (backslashes; majority)
#   2. "Index: nt/private/<path>" + a 67-char "===" line   (forward slashes)
# Both strip to the same -p2 relative path ("mvdm/...").

# A UTF-8 BOM saved onto a .patch by a Windows editor makes line 1 read
# "<BOM>--- NT4\private\..." -- which matches no /^--- / rule, so that whole
# first file segment becomes invisible to every parser below (and to the patch
# tool, which then reports "can't find file to patch"). Every awk pass strips a
# leading BOM; generate always writes the files back without one.

# Detect a patch's header style: prints "index" or "minus".
patch_style() {
  if grep -q '^Index: ' "$1" 2>/dev/null && ! grep -q '^--- ' "$1" 2>/dev/null
  then echo index; else echo minus; fi
}

# Emit header line(s) for a -p2 relative path in the requested style.
emit_header() { # $1 = path (forward slashes)  $2 = style
  if [ "${2:-minus}" = index ]; then
    printf 'Index: nt/private/%s\n' "$1"
    printf '%s\n' '==================================================================='
  else
    local bs; bs=$(printf '%s' "$1" | tr '/' '\\')
    printf -- '--- NT4\\private\\%s\n' "$bs"
    printf -- '+++ nt\\private\\%s\n'  "$bs"
  fi
}

# Prepare a patch for GNU patch:
#  * "--- "/"+++ " headers: backslashes -> slashes (so -p2 splits on every OS).
#  * STRUCTURAL lines (headers, Index:, "===" rule, the bare "---" change
#    separator, and "NaM" hunk commands): strip any trailing CR, otherwise the
#    CR corrupts filename detection / hunk parsing on GNU patch.
#  * CONTENT lines ("<", ">", context) are left byte-for-byte, so their CRLF (or
#    LF) still matches the worktree file and the result keeps a uniform EOL.
normalize_patch() {
  awk '
  NR==1 { sub(/^\357\273\277/, "") }   # tolerate a UTF-8 BOM on line 1
    /^--- / || /^\+\+\+ / { gsub(/\\/, "/"); sub(/\r$/, ""); print; next }
    /^Index: / || /^==/ || /^---\r?$/ || /^[0-9]/ { sub(/\r$/, ""); print; next }
    { print }
  ' "$1"
}

# Same as normalize_patch, but also forces CONTENT lines' EOL to match
# $TREE_EOL. Used before feeding to the patch tool when we've re-normalised
# the target files to a specific EOL: GNU patch refuses to apply hunks whose
# context bytes don't byte-match the file's line endings, so we align them.
normalize_patch_for_tree() {
  awk -v eol="${TREE_EOL:-}" '
  NR==1 { sub(/^\357\273\277/, "") }   # tolerate a UTF-8 BOM on line 1
    /^--- / || /^\+\+\+ / { gsub(/\\/, "/"); sub(/\r$/, ""); print; next }
    /^Index: / || /^==/ || /^---\r?$/ || /^[0-9]/ { sub(/\r$/, ""); print; next }
    {
      if (eol == "crlf")      { sub(/\r$/, ""); print $0 "\r" }
      else if (eol == "lf")   { sub(/\r$/, ""); print $0 }
      else                    { print }
    }
  ' "$1"
}

# Decide the tree's target EOL for git storage.
#   GP_EOL if set, else sniff from a sample of tree files (majority wins),
#   else default crlf (the NT source convention).
# Sets $TREE_EOL globally (crlf|lf).
decide_tree_eol() { # $1 = tree root
  if [ -n "${GP_EOL:-}" ]; then
    TREE_EOL="$GP_EOL"; return
  fi
  local n_lf=0 n_crlf=0 f
  while IFS= read -r f; do
    [ -f "$f" ] || continue
    # Skip binary files -- their trailing bytes aren't line-endings.
    # Binary-file check: bash strips NUL from $'\0', so use od-c and match
    # the literal '\0' token in its escaped output.
    head -c 8192 "$f" 2>/dev/null | LC_ALL=C od -An -c 2>/dev/null | LC_ALL=C grep -q '\\0' && continue
    if head -c 100000 "$f" | LC_ALL=C grep -q $'\r'; then
      n_crlf=$((n_crlf+1))
    else
      n_lf=$((n_lf+1))
    fi
    [ $((n_lf + n_crlf)) -ge 20 ] && break
  done < <(find "$1" -type f ! -path '*/.git/*' ! -name .gitattributes 2>/dev/null | head -60)
  if [ "$n_crlf" -gt "$n_lf" ]; then
    TREE_EOL=crlf
  elif [ "$n_lf" -gt "$n_crlf" ]; then
    TREE_EOL=lf
  else
    TREE_EOL=crlf   # tie or empty: NT convention
  fi
}

# Normalise a single file's EOL to $TREE_EOL. Skips binary files (contain NUL).
# No-op if TREE_EOL is unset/native.
normalize_file_eol() { # $1 = file
  [ -f "$1" ] || return 0
  # See note in decide_tree_eol on why bash's $'\0' can't be used here.
  head -c 8192 "$1" 2>/dev/null | LC_ALL=C od -An -c 2>/dev/null | LC_ALL=C grep -q '\\0' && return 0
  case "${TREE_EOL:-}" in
    crlf) sed -i -e 's/\r$//' -e 's/$/\r/' "$1" 2>/dev/null || true ;;
    lf)   sed -i -e 's/\r$//'              "$1" 2>/dev/null || true ;;
  esac
}

# Normalise every file under a tree root to $TREE_EOL.
normalize_tree_eol() { # $1 = root
  local f
  while IFS= read -r f; do
    normalize_file_eol "$f"
  done < <(find "$1" -type f ! -path '*/.git/*' ! -name .gitattributes 2>/dev/null)
}

# Files referenced (in original order) by a single patch file, as -p2 paths.
# Handles both header styles; never fails (no grep), so it is set -e safe.
files_in_patch() {
  awk '
  NR==1 { sub(/^\357\273\277/, "") }   # tolerate a UTF-8 BOM on line 1
    /^--- /    { s=$0; sub(/^--- /,"",s);    gsub(/\\/,"/",s); sub(/[ \t\r]+$/,"",s);
                 sub(/^NT4\/private\//,"",s); print s; next }
    /^Index: / { s=$0; sub(/^Index: /,"",s); gsub(/\\/,"/",s); sub(/[ \t\r]+$/,"",s);
                 sub(/^nt\/private\//,"",s); print s; next }
  ' "$1"
}

# Emit a patch keeping or dropping the segments for a given set of files.
#   mode=drop : emit every file EXCEPT those listed (used when applying, so a
#               "frozen" file -- referenced but absent from the tree, e.g. a
#               file patched then deleted by patch.cmd -- is skipped).
#   mode=keep : emit ONLY the listed files' segments (used to lift a frozen
#               file's hunk verbatim into the regenerated patch).
# A segment = a "--- "/"Index: " header and everything up to the next header.
patch_filter() {  # $1=patchfile  $2=keep|drop  $3=file-with-one-path-per-line
  awk -v mode="$2" -v flist="$3" '
    BEGIN { while ((getline l < flist) > 0) if (l!="") sel[l]=1 }
  NR==1 { sub(/^\357\273\277/, "") }   # tolerate a UTF-8 BOM on line 1

    function pathof(line,  s) {
      s=line; sub(/^--- /,"",s); sub(/^Index: /,"",s);
      gsub(/\\/,"/",s); sub(/[ \t\r]+$/,"",s);
      sub(/^NT4\/private\//,"",s); sub(/^nt\/private\//,"",s); return s }
    /^--- / || /^Index: / { cur = (pathof($0) in sel) }
    { if ((mode=="keep") ? cur : !cur) print }
  ' "$1"
}

# Apply a patch FORWARD into a working dir. GNU patch (>=2.7) will not create a
# new file from this project's prepended-header normal-diff convention, so we
# pre-create any missing target file as empty; a "0a1,N" hunk then fills it.
# This keeps behaviour identical across GNU patch and the bundled util/patch.exe.
# apply_forward <patch> <dir> [frozenlist]
# With a frozen list, segments for frozen files are dropped before applying (and
# not pre-created), so a referenced-but-deleted file does not derail the patch.
# Files that apply_forward had to create empty because they were absent from
# the tree, and the patch tool's own output -- both kept for diagnose_apply.
APPLY_LOG=""
APPLY_PRECREATED=""
APPLY_REJECTS=""
apply_forward() {
  local pf="$1" dir="$2" frozen="${3:-}" rel
  local src="$pf"
  if [ -n "$frozen" ]; then
    src=$(mktemp); patch_filter "$pf" drop "$frozen" > "$src"
  fi
  APPLY_PRECREATED=""
  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    if [ ! -e "$dir/$rel" ]; then
      mkdir -p "$dir/$(dirname "$rel")"
      : > "$dir/$rel"
      APPLY_PRECREATED="$APPLY_PRECREATED$rel"$'\n'
    fi
  done < <(files_in_patch "$src")
  local rc=0
  rm -f "$APPLY_LOG"; APPLY_LOG=$(mktemp)
  # Keep the patch tool's diagnostics: "Hunk #3 FAILED at 412" is the single
  # most useful line when a replay stops, and throwing it away turned every
  # failure into a bare "forward-apply FAILED". diagnose_apply prints it.
  normalize_patch_for_tree "$src" | "$PATCHBIN" -N -p2 -d "$dir" --no-backup-if-mismatch >"$APPLY_LOG" 2>&1 || rc=$?
  # Note the rejects now: the caller may restore the tree before diagnosing.
  APPLY_REJECTS=""
  [ "$rc" = 0 ] || APPLY_REJECTS=$(find "$dir" -name '*.rej' 2>/dev/null | head -20)
  [ -n "$frozen" ] && rm -f "$src"
  return $rc
}

# Explain a failed apply_forward: the patch tool's own output, any .rej files
# left behind, and a per-file verdict naming the first file whose hunks do not
# match -- plus WHY, which for the experimental modules is almost always
# "absent from the --src tree" (a prerequisite that patch.cmd creates by
# copying/renaming files rather than by patching; see `stage`).
# Call it on a tree restored to its pre-apply state, so the dry runs are clean.
diagnose_apply() { # $1 = patchfile  $2 = dir  $3 = frozen list (may be empty)
  local pf="$1" dir="$2" frozen="${3:-}" rel seg rc out state
  {
    echo "---- patch tool output -------------------------------------------"
    if [ -n "$APPLY_LOG" ] && [ -s "$APPLY_LOG" ]; then sed 's/^/  /' "$APPLY_LOG"
    else echo "  (none)"; fi
    if [ -n "$APPLY_REJECTS" ]; then
      echo "---- rejects the patch tool wrote --------------------------------"
      printf '%s\n' "$APPLY_REJECTS" | sed "s#^$dir/#  #"
    fi
    echo "---- per-file dry run --------------------------------------------"
  } >&2
  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    if [ -n "$frozen" ] && grep -qxF "$rel" "$frozen" 2>/dev/null; then
      printf '  %-62s skipped (frozen)\n' "$rel" >&2; continue
    fi
    state=present
    [ -e "$dir/$rel" ] || state="ABSENT from the source tree"
    seg=$(mktemp); patch_filter "$pf" keep <(printf '%s\n' "$rel") > "$seg"
    [ -e "$dir/$rel" ] || { mkdir -p "$dir/$(dirname "$rel")"; : > "$dir/$rel"; }
    rc=0
    out=$(normalize_patch_for_tree "$seg" | "$PATCHBIN" -N -p2 -d "$dir" --dry-run 2>&1) || rc=$?
    if [ "$rc" = 0 ]; then
      printf '  %-62s ok\n' "$rel" >&2
    else
      printf '  %-62s FAILS  [%s]\n' "$rel" "$state" >&2
      printf '%s\n' "$out" | sed 's/^/      /' >&2
    fi
    rm -f "$seg"
  done < <(files_in_patch "$pf")
  echo "------------------------------------------------------------------" >&2
}

# Try to REVERSE a patch fragment in $GITREPO. Dry-runs first so a fragment that
# won't fully invert leaves the tree untouched (no partial/rejected application).
# Returns 0 if reversed, 1 if it cannot be reversed.
try_reverse() {  # $1 = fragment file
  normalize_patch_for_tree "$1" | "$PATCHBIN" -s -R -p2 -d "$GITREPO" --dry-run >/dev/null 2>&1 || return 1
  normalize_patch_for_tree "$1" | "$PATCHBIN" -s -R -p2 -d "$GITREPO" --no-backup-if-mismatch >/dev/null 2>&1
}

# --- canonical apply order --------------------------------------------------
# Emits TAB-separated: TARGET_REL <tab> TAG <tab> NAME <tab> ABS_PATCHFILE
# TARGET_REL is the patch's path under PATCHROOT (where generate writes it back).
# TAG is the grouping label (-> commit "Repo:" trailer).
order() {
  local f base
  _emit() { printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$4"; }

  for f in "$PATCHROOT"/patches/common/*.patch; do
    [ -e "$f" ] || continue; base=$(basename "$f" .patch)
    _emit "patches/common/$(basename "$f")" common "$base" "$f"
  done

  for f in "$PATCHROOT"/patches/"$REPO"/*.patch; do
    [ -e "$f" ] || continue; base=$(basename "$f" .patch)
    _emit "patches/$REPO/$(basename "$f")" "$REPO" "$base" "$f"
  done

  # Experimental modules are only in scope for SCOPE=all.
  [ "$SCOPE" = all ] || { return 0; }

  # experimental/cvidc-new
  f="$PATCHROOT/experimental/cvidc-new/cvidc-new.patch"
  [ -e "$f" ] && _emit "experimental/cvidc-new/cvidc-new.patch" cvidc-new cvidc-new "$f"
  if [ "$REPO" = minnt ]; then
    f="$PATCHROOT/experimental/cvidc-new/cvidc-minnt.patch"
    [ -e "$f" ] && _emit "experimental/cvidc-new/cvidc-minnt.patch" cvidc-new cvidc-minnt "$f"
  fi

  # experimental/haxm
  if [ "$REPO" = minnt ]; then
    for f in "$PATCHROOT"/experimental/haxm/minnt/*.patch; do
      [ -e "$f" ] || continue; base=$(basename "$f" .patch)
      _emit "experimental/haxm/minnt/$(basename "$f")" haxm "$base" "$f"
    done
    f="$PATCHROOT/experimental/haxm/haxm-dpmi.patch"
    [ -e "$f" ] && _emit "experimental/haxm/haxm-dpmi.patch" haxm haxm-dpmi "$f"
  else
    for f in "$PATCHROOT"/experimental/haxm/*.patch; do
      [ -e "$f" ] || continue; base=$(basename "$f" .patch)
      _emit "experimental/haxm/$(basename "$f")" haxm "$base" "$f"
    done
  fi

  # experimental/hyperv (minnt only per patch.cmd). Must follow haxm: hyperv's
  # timer.patch edits softpc.new\host\src\nt_timer.c, which haxm-ccpu.patch
  # has already changed, so its line numbers assume the post-haxm state.
  if [ "$REPO" = minnt ]; then
    for f in "$PATCHROOT"/experimental/hyperv/minnt/*.patch; do
      [ -e "$f" ] || continue; base=$(basename "$f" .patch)
      _emit "experimental/hyperv/minnt/$(basename "$f")" hyperv "$base" "$f"
    done
  fi

  # experimental/adlib (minnt only per patch.cmd)
  if [ "$REPO" = minnt ]; then
    for f in "$PATCHROOT"/experimental/adlib/*.patch; do
      [ -e "$f" ] || continue; base=$(basename "$f" .patch)
      _emit "experimental/adlib/$(basename "$f")" adlib "$base" "$f"
    done
  fi

  # experimental/vesa. The order here is load-bearing and is NOT alphabetical:
  # vesa.patch introduces the banked V7/VBE support and vesa-lfb.patch adds the
  # VBE 2.0 linear-frame-buffer path on top of it. vesa\patch.cmd names the two
  # explicitly for exactly that reason, so mirror its list rather than globbing
  # -- a glob sorts "vesa-lfb" BEFORE "vesa" ('-' < '.') and silently inverts
  # the dependency, which shows up later as hunks landing at the wrong offsets
  # in v7_video.c / vga_prts.c.
  for base in vesa vesa-lfb; do
    f="$PATCHROOT/experimental/vesa/$base.patch"
    [ -e "$f" ] || continue
    _emit "experimental/vesa/$base.patch" vesa "$base" "$f"
  done
  # Any further vesa patch added later, after the two known ones.
  for f in "$PATCHROOT"/experimental/vesa/*.patch; do
    [ -e "$f" ] || continue; base=$(basename "$f" .patch)
    case "$base" in vesa|vesa-lfb) continue ;; esac
    _emit "experimental/vesa/$(basename "$f")" vesa "$base" "$f"
  done

  # experimental/vddmem -- last in patch.cmd, after vesa. Its patch.cmd xcopies
  # softpc.new\host\{inc,src}\nt_vddcap.* into the tree before patching (see
  # stage_prep_vddmem_pre), then applies its patches with -N -p2. Applies to
  # both repos: vddmem\patch.cmd has no REPO branch.
  for f in "$PATCHROOT"/experimental/vddmem/*.patch; do
    [ -e "$f" ] || continue; base=$(basename "$f" .patch)
    _emit "experimental/vddmem/$(basename "$f")" vddmem "$base" "$f"
  done
  return 0
}

# All referenced files across the whole apply order, de-duplicated.
all_files() {
  order | cut -f4 | while IFS= read -r p; do files_in_patch "$p"; done | sort -u
  return 0
}

git_q() { git -C "$GITREPO" "$@"; }

# Portable trailer reader (git 2.20+ lacks %(trailers:key=...) pretty format).
# trailer <commit> <key>  ->  first matching trailer value
trailer() {
  git_q show -s --format=%B "$1" | sed -n "s/^$2: //p" | sed -n '1p'
}

# --- staging: replay patch.cmd's out-of-patch file surgery ------------------
# patch.cmd (and each experimental/*/patch.cmd) does more than apply patches.
# It creates directories, copies headers between directories, renames and
# deletes files and runs two sed fixups -- and those steps are PREREQUISITES
# for the patches that follow. The clearest case is cvidc-new: its patch.cmd
# materialises mvdm\softpc.new\base\cvidcnew from experimental\cvidc-new\src
# plus a copy of the ALREADY PATCHED cvidc headers, and only then does
# cvidc-new.patch edit evid_c.h / evidfunc.h in there. Nothing in the .patch
# files describes that, so a pristine tree can never satisfy them: gitpatch's
# "pre-create the target empty" fallback leaves the hunks with nothing to
# match and the replay stops.
#
# `stage` replays the WHOLE pipeline -- prep steps and patches, in patch.cmd's
# order -- into a scratch copy of a pristine tree, yielding exactly the tree an
# autobuild produces. `bootstrap --mode scratch` then runs the ordinary,
# well-tested --mode patched reverse-apply against that tree, so a .patchsrc
# can be built from nothing but the ntvdmpatch repo and a pristine source tree.
#
# The prep steps below are a line-by-line transcription of the .cmd files; keep
# them in sync when a patch.cmd changes.

st_log() { echo "[gitpatch:stage] $*" >&2; }

# copy /Y FILE FILE  -- a missing source is tolerated, exactly like a cmd
# script that never checks errorlevel.
st_copy() { [ -f "$1" ] || return 0; mkdir -p "$(dirname "$2")"; cp -f "$1" "$2"; }

# Case-insensitive copy of one name out of a directory. cmd is case-blind and
# the NT sources are not consistently cased (patch.cmd asks for "CpuInt_c.h",
# the file on disk is "cpuint_c.h"), so a case-sensitive filesystem needs this.
st_copy_ci() { # $1 = src dir  $2 = name  $3 = dest dir
  local hit; hit=$(find "$1" -maxdepth 1 -iname "$2" -type f 2>/dev/null | head -1)
  [ -n "$hit" ] || return 0
  mkdir -p "$3"; cp -f "$hit" "$3/$(basename "$hit")"
}

# xcopy /S /Y SRCDIR DESTDIR\  -- copies the CONTENTS of SRCDIR into DESTDIR.
# Every st_xcopy source is a module tree under $PATCHROOT, i.e. files that are
# NOT part of the source tree and carry the patch repo's own line endings. Pull
# them onto the tree's convention, or a later patch against one of these overlaid
# files finds context bytes that don't match. No-op when both sides are already
# CRLF, which is the normal Windows case.
st_xcopy() {
  [ -d "$1" ] || return 0
  mkdir -p "$2"; cp -Rf "$1"/. "$2"/
  [ -n "${TREE_EOL:-}" ] || return 0
  local f
  while IFS= read -r f; do normalize_file_eol "$2/${f#$1/}"; done < <(find "$1" -type f 2>/dev/null)
  return 0
}
st_del()   { rm -f "$1"; }
st_ren()   { [ -e "$1" ] || return 0; rm -rf "$2"; mv "$1" "$2"; }

# Tolerant forward apply, mirroring `util\patch.exe -N -p2 -i %%I` inside a cmd
# FOR loop: a patch whose target does not exist in this repo flavour (e.g. the
# dpmi\486 sources, which only exist in the old-src tree) simply fails and the
# loop moves on. Unlike apply_forward we do NOT pre-create missing targets --
# patch.exe doesn't either, and pre-creating would silently invent empty files.
st_patch() { # $1 = patchfile  $2 = tree root
  [ -f "$1" ] || return 0
  local rc=0 out
  # Align the patch's CONTENT line endings with the tree's (set by cmd_stage).
  # On a Windows CRLF tree against these CRLF patches this is the identity; it
  # only matters when the sources were checked out with LF (e.g. on Linux),
  # where unaligned context bytes make every hunk mismatch.
  out=$(normalize_patch_for_tree "$1" | "$PATCHBIN" -N -p2 -d "$2" --no-backup-if-mismatch 2>&1) || rc=$?
  if [ "$rc" != 0 ]; then
    st_log "  note: ${1#$PATCHROOT/} rc=$rc (patch.cmd ignores this too)"
    printf '%s\n' "$out" | grep -E 'FAILED|No file|can.t find|Reversed' | sed 's/^/      /' >&2 || true
  fi
  return 0
}

# ---- patch.cmd, before patches\common + patches\<repo> ---------------------
stage_prep_begin() { # $1 = tree
  local T="$1"
  local C="$T/mvdm/softpc.new/base/cvidc"
  local P="$T/mvdm/softpc.new/host/inc/x86/prod"
  mkdir -p "$P" "$T/mvdm/softpc.new/host/inc/x86/pig"
  local h
  for h in gdpvar.h sas4gen.h cpu_c.h CpuInt_c.h evid_c.h; do st_copy_ci "$C" "$h" "$P"; done
  st_copy "$T/mvdm/softpc.new/host/inc/mips/prod/pigreg_c.h" "$P/pigreg_c.h"
  st_copy "$PATCHROOT/patches/common/fmstubs.c" "$T/mvdm/softpc.new/obj.vdm/fmstubs.c"
  normalize_file_eol "$T/mvdm/softpc.new/obj.vdm/fmstubs.c"
  # MinNT-specific: the softpc host build needs these two monitor sources.
  if [ -f "$T/mvdm/v86/monitor/x86/vdpm.c" ]; then
    st_copy "$T/mvdm/v86/monitor/x86/vdpm.c"     "$T/mvdm/softpc.new/host/src/vdpm.c"
    st_copy "$T/mvdm/v86/monitor/x86/longpath.c" "$T/mvdm/softpc.new/host/src/longpath.c"
  fi
  # "Fixing CVID": collapse the generated trampolines in cvidc\s????0*.c into a
  # goto. The expression is verbatim from patch.cmd (GNU sed reads \t as TAB).
  local f n=0
  for f in "$C"/s????0*.c; do
    [ -e "$f" ] || continue
    "$SEDBIN" -i 's/\tIUH\treturnValue,v1=0,v2=0,v3=0,v4=0;\t\treturnValue\t=\t\(.*\)(v1,v2,v3,v4);\treturn(returnValue);\t/goto \1;/g' "$f"
    n=$((n+1))
  done
  st_log "prep: headers staged into host\\inc\\x86\\prod, CVID fixup on $n file(s)"
}

# ---- patch.cmd, after the core patch sets ----------------------------------
stage_prep_core_done() { # $1 = tree
  local T="$1" P="$1/mvdm/softpc.new/host/inc/x86/prod"
  st_copy "$T/mvdm/softpc.new/base/ccpu386/cpu4gen.h"  "$P/cpu4gen.h"
  st_copy "$T/mvdm/softpc.new/base/ccpu386/ccpusas4.h" "$P/ccpusas4.h"
  st_copy "$T/mvdm/softpc.new/base/cvidc/evidgen.h"    "$P/evidgen.h"
  mkdir -p "$T/mvdm/softpc.new/host/inc/x86/pig"
  cp -f "$P"/* "$T/mvdm/softpc.new/host/inc/x86/pig/" 2>/dev/null || true
  # These two are now owned by host\inc\x86\prod; the ccpu386 copies must go,
  # which is why gitpatch has to "freeze" ccpu386\evidgen.h in patched mode.
  st_del "$T/mvdm/softpc.new/base/ccpu386/gdpvar.h"
  st_del "$T/mvdm/softpc.new/base/ccpu386/evidgen.h"
  st_log "prep: central headers published to host\\inc\\x86\\{prod,pig}"
}

# ---- experimental/cvidc-new/patch.cmd --------------------------------------
stage_prep_cvidc_new() { # $1 = tree
  local T="$1"
  local N="$T/mvdm/softpc.new/base/cvidcnew" C="$T/mvdm/softpc.new/base/cvidc"
  mkdir -p "$N"
  st_xcopy "$PATCHROOT/experimental/cvidc-new/src" "$N"
  local h
  for h in access_c.h ccpudefs.inc cpuint_c.h ev_glue.c evid_c.h evidfunc.c \
           evidfunc.h evidgen.h fm_c.h fpu_c.h gdebug.h gdpvar.h gldc_c.h \
           page_c.h prot_c.h segreg_c.h trace_c.h vglfunc.c makefile; do
    st_copy_ci "$C" "$h" "$N"
  done
  st_log "prep: cvidcnew materialised from experimental\\cvidc-new\\src + patched cvidc"
}

# Runs BETWEEN cvidc-new.patch and cvidc-minnt.patch, as patch.cmd does.
stage_prep_cvidc_new_mid() { # $1 = tree
  local T="$1" s
  for s in sources sources.inc; do
    if [ -f "$T/mvdm/softpc.new/obj.vdm/$s" ]; then
      "$SEDBIN" -i 's/\\cvidc\\/\\cvidcnew\\/g' "$T/mvdm/softpc.new/obj.vdm/$s"
    fi
  done
  if [ "$REPO" = minnt ]; then
    for s in "$T/mvdm/softpc.new/base/cvidcnew/sources" \
             "$T/mvdm/softpc.new/base/cvidcnew/test/sources"; do
      if [ -f "$s" ]; then
        "$SEDBIN" -i 's/\$(BASEDIR)\\private/\$(PROJECT_ROOT)/g; s/386_STDCALL/X86_STDCALL/g' "$s"
      fi
    done
  fi
  return 0
}

# ---- experimental/haxm/patch.cmd -------------------------------------------
stage_prep_haxm_pre()  { st_xcopy "$PATCHROOT/experimental/haxm/v86" "$1/mvdm/v86"; }
stage_prep_haxm_post() { # $1 = tree
  local T="$1"
  [ "$REPO" = minnt ] || return 0
  st_ren "$T/mvdm/v86/haxm/i386" "$T/mvdm/v86/haxm/x86"
  st_del "$T/mvdm/v86/haxm/x86/sources"
  st_del "$T/mvdm/v86/haxm/makefile"
  st_del "$T/mvdm/v86/haxm/sources"
  # Overlays the minnt build files for the haxm module itself (v86\haxm\*).
  # It deliberately does NOT ship mvdm\v86\dirs: that file is patched once, by
  # haxm-ccpu.patch, to "DIRS= $(V86MON)", and bld-minnt.cmd sets V86MON to
  # haxm or hyperv (empty for a CCPU build). An earlier revision overlaid
  # mvdm\v86\dirs here, which clobbered that patch and forced the file to be
  # frozen -- don't reintroduce it. (build.exe ignores !if in a dirs file, so
  # the macro is the only way to select the directory.)
  st_xcopy "$PATCHROOT/experimental/haxm/minnt/v86" "$T/mvdm/v86"
  st_log "prep: haxm i386->x86, minnt build files overlaid"
}

# ---- experimental/hyperv/patch.cmd -----------------------------------------
# patch.cmd xcopies v86 both before and after patching; the second pass is a
# no-op here (no hyperv patch touches mvdm\v86\hyperv) but is kept for fidelity.
stage_prep_hyperv_pre()  { st_xcopy "$PATCHROOT/experimental/hyperv/v86" "$1/mvdm/v86"; }
stage_prep_hyperv_post() { st_xcopy "$PATCHROOT/experimental/hyperv/v86" "$1/mvdm/v86"; }

# ---- experimental/adlib/patch.cmd ------------------------------------------
stage_prep_adlib_pre() { st_xcopy "$PATCHROOT/experimental/adlib/host" "$1/mvdm/softpc.new/host"; }

# ---- experimental/vesa/patch.cmd -------------------------------------------
stage_prep_vesa_pre() { st_xcopy "$PATCHROOT/experimental/vesa/softpc.new" "$1/mvdm/softpc.new"; }

# ---- experimental/vddmem/patch.cmd -----------------------------------------
# xcopy /S /Y softpc.new %BASEPATH%\mvdm\softpc.new\  -- drops nt_vddcap.{c,h}
# in before vddmem.patch, which wires them into host\src\sources.inc.
stage_prep_vddmem_pre() { st_xcopy "$PATCHROOT/experimental/vddmem/softpc.new" "$1/mvdm/softpc.new"; }

# `stage` replays step 8 of doc/minnt.txt (ntvdmpatch\patch.cmd) only. Steps
# 3-4 -- minnt\prepare.cmd and minnt\patch.cmd, which overlay the minntfix
# files and swap the old DPMI tree into place -- need the SDK/old-src archives
# and are a one-off repository preparation, so they stay outside gitpatch.
# Spot the most visible markers and say so, rather than silently staging a
# tree in which a third of the patches find no target.
stage_check_prereqs() { # $1 = tree
  [ "$REPO" = minnt ] || return 0
  local T="$1" miss=""
  [ -f "$T/mvdm/dpmi/486/dxstrt.asm" ] || miss="$miss mvdm\\dpmi\\486\\ (old DPMI swap)"
  [ -f "$T/mvdm/dpmi32/dpmi32p.h" ]    || miss="$miss mvdm\\dpmi32\\dpmi32p.h (old DPMI swap)"
  [ -d "$T/mvdm/wow16/kernel31" ]      || miss="$miss mvdm\\wow16\\kernel31 (minntfix overlay)"
  [ -n "$miss" ] || return 0
  st_log "WARNING: --src does not look prepared. Missing:$miss"
  st_log "         Run ntvdmpatch\\minnt\\prepare.cmd and ntvdmpatch\\minnt\\patch.cmd"
  st_log "         (steps 3-4 of doc/minnt.txt) on the tree first. Staging continues,"
  st_log "         but patches targeting those paths will find no file."
  return 0
}

# Hook dispatch, keyed on the tag column of order(). Keeping the drive loop in
# order() (rather than a second hand-written list) means stage and bootstrap
# can never disagree about which patch applies when.
stage_pre() { # $1 = tag  $2 = tree
  case "$1" in
    common)     stage_prep_begin      "$2" ;;
    cvidc-new)  stage_prep_cvidc_new  "$2" ;;
    haxm)       stage_prep_haxm_pre   "$2" ;;
    hyperv)     stage_prep_hyperv_pre "$2" ;;
    adlib)      stage_prep_adlib_pre  "$2" ;;
    vesa)       stage_prep_vesa_pre   "$2" ;;
    vddmem)     stage_prep_vddmem_pre "$2" ;;
  esac
}
stage_post() { # $1 = tag  $2 = tree
  case "$1" in
    minnt|old-src) stage_prep_core_done   "$2" ;;
    haxm)          stage_prep_haxm_post   "$2" ;;
    hyperv)        stage_prep_hyperv_post "$2" ;;
  esac
}
stage_mid() { # $1 = tag  $2 = patchset name  $3 = tree
  case "$1/$2" in
    cvidc-new/cvidc-new) stage_prep_cvidc_new_mid "$3" ;;
  esac
}

# --- subcommand: stage ------------------------------------------------------
cmd_stage() {
  local SRC="" DEST="" FORCE=0
  SCOPE=all
  while [ $# -gt 0 ]; do
    case "$1" in
      --src)   SRC="$2"; shift 2;;
      --dest)  DEST="$2"; shift 2;;
      --scope) SCOPE="$2"; shift 2;;
      --eol)   GP_EOL="$2"; export GP_EOL; shift 2;;
      --force) FORCE=1; shift;;
      *) die "stage: unknown arg $1";;
    esac
  done
  [ -n "$SRC" ]  || die "stage: --src DIR required (a PRISTINE, unpatched tree, e.g. .../minnt/base)"
  [ -d "$SRC" ]  || die "stage: source dir not found: $SRC"
  [ -n "$DEST" ] || die "stage: --dest DIR required (scratch tree to build; must not exist)"
  case "$SCOPE" in core|all) ;; *) die "stage: --scope must be core or all";; esac
  if [ -e "$DEST" ]; then
    [ "$FORCE" = 1 ] || die "stage: $DEST exists (use --force to recreate)"
    rm -rf "$DEST"
  fi

  st_log "copying pristine tree $SRC -> $DEST"
  mkdir -p "$DEST"
  cp -a "$SRC"/. "$DEST"/

  # basepath.cmd picks the repo flavour from this marker file. Honour an
  # explicit GP_REPO, otherwise detect it the same way.
  if [ -z "${GP_REPO:-}" ]; then
    if [ -f "$DEST/mvdm/softpc.new/obj.vdm/sources.inc" ]; then REPO=minnt; else REPO=old-src; fi
    st_log "detected REPO=$REPO (override with GP_REPO=minnt|old-src)"
  fi
  stage_check_prereqs "$DEST"
  decide_tree_eol "$DEST"
  st_log "SCOPE=$SCOPE  PATCHBIN=$PATCHBIN  SEDBIN=$SEDBIN  tree EOL=$TREE_EOL"

  local prev_tag="" count=0
  while IFS=$'\t' read -r target tag name abs; do
    if [ "$tag" != "$prev_tag" ]; then
      [ -n "$prev_tag" ] && stage_post "$prev_tag" "$DEST"
      st_log "== $tag"
      stage_pre "$tag" "$DEST"
      prev_tag="$tag"
    fi
    st_patch "$abs" "$DEST"
    stage_mid "$tag" "$name" "$DEST"
    count=$((count+1))
  done < <(order)
  [ -n "$prev_tag" ] && stage_post "$prev_tag" "$DEST"

  st_log "staged $count patch(es) into $DEST"
  st_log "this tree is equivalent to running patch.cmd on a pristine BASEPATH"
  return 0
}

# --- subcommand: bootstrap --------------------------------------------------
cmd_bootstrap() {
  local SRC="" MODE=patched FORCE=0
  SCOPE=all                             # manage the COMPLETE patch set by default
  while [ $# -gt 0 ]; do
    case "$1" in
      --src) SRC="$2"; shift 2;;
      --mode) MODE="$2"; shift 2;;        # patched (default) | clean | scratch
      --scope) SCOPE="$2"; shift 2;;      # all (default) | core
      --eol) GP_EOL="$2"; export GP_EOL; shift 2;;   # crlf | lf -- force git storage EOL
      --force) FORCE=1; shift;;
      *) die "bootstrap: unknown arg $1";;
    esac
  done
  [ -n "$SRC" ] || die "bootstrap: --src DIR required (the source tree = BASEPATH, e.g. ...\\nt\\private or ...\\minnt\\base)"
  [ -d "$SRC" ] || die "bootstrap: source dir not found: $SRC"
  case "$MODE" in patched|clean|scratch) ;; *) die "bootstrap: --mode must be patched, clean or scratch";; esac
  case "$SCOPE" in core|all) ;; *) die "bootstrap: --scope must be core or all";; esac
  case "${GP_EOL:-}" in ""|crlf|lf) ;; *) die "bootstrap: --eol / GP_EOL must be crlf or lf";; esac

  if [ -e "$GITREPO" ]; then
    [ "$FORCE" = 1 ] || die "bootstrap: $GITREPO exists (use --force to recreate)"
    rm -rf "$GITREPO"
  fi
  mkdir -p "$GITREPO"

  # scratch = "I only have a pristine tree and the ntvdmpatch repo". Build the
  # fully-patched tree ourselves (prep steps included -- see `stage`), then fall
  # through to the ordinary patched-mode reverse-apply against it. That reuses
  # the proven path instead of trying to teach the forward replay about the
  # out-of-patch file surgery, which could never land in the base commit.
  local STAGED=""
  if [ "$MODE" = scratch ]; then
    STAGED="${GP_STAGE_DIR:-$GITREPO.staged}"
    log "mode scratch: staging a fully-patched tree at $STAGED"
    local __scope_save="$SCOPE"          # cmd_stage always stages the full set
    cmd_stage --src "$SRC" --dest "$STAGED" --force
    SCOPE="$__scope_save"
    SRC="$STAGED"; MODE=patched
    log "mode scratch: staging done, continuing as --mode patched"
    log "  (the staged tree is kept at $STAGED -- delete it when you no longer need it)"
  fi

  log "MODE=$MODE  SCOPE=$SCOPE  REPO=$REPO  SRC=$SRC  GITREPO=$GITREPO"
  log "PATCHBIN=$PATCHBIN  DIFFBIN=$DIFFBIN"

  # Metadata (frozen list, saved originals) lives under .git so git never tracks
  # it but generate/verify can still read it. The frozen list starts empty.
  local FROZEN; FROZEN=$(mktemp)

  # The built tree = base + ALL patches (+ post-patch file surgery). To recover
  # the base we must peel back the WHOLE stack, even when only managing a subset
  # later -- otherwise an experimental change left on top of, say, monitor.patch's
  # files makes its reverse mismatch. So copy/reverse use the full order; only the
  # forward replay (step 4) is limited to --scope.
  local copy_scope="$SCOPE"
  [ "$MODE" = patched ] && copy_scope=all

  # 1. Copy every referenced file (that exists) from the source tree. In patched
  #    mode a referenced file that is ABSENT was patched and then deleted by
  #    patch.cmd (e.g. ccpu386\evidgen.h) -- seed it as "frozen".
  log "copying referenced files from source tree..."
  local n=0 missing=0 __ctrlz=0 __outside=0
  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    # Paths that escape the .patchsrc root via '../' (e.g. monitor.patch's
    # NT4\private\..\public\sdk\inc\nt_vdd.h) can't be tracked by git -- the
    # cp destination would land outside the worktree, so the change vanishes.
    # Freeze them: their hunks are lifted verbatim from the original .patch
    # at generate time, and dropped from apply so they don't derail patch.
    if [ "${rel#../}" != "$rel" ]; then
      echo "$rel" >> "$FROZEN"
      __outside=$((__outside+1))
      continue
    fi
    if [ -f "$SRC/$rel" ]; then
      mkdir -p "$GITREPO/$(dirname "$rel")"
      cp -p "$SRC/$rel" "$GITREPO/$rel"
      # Strip DOS EOF marker (0x1A / Ctrl-Z) at ingest. util/patch.exe silently
      # removes 0x1A on forward-apply, so a base with 0x1A would diff against
      # every subsequent commit -- injecting spurious trailing "delete Ctrl-Z"
      # hunks into the regenerated .patch that then fail to apply on verify.
      # tr -d is a no-op on files without 0x1A, so this is safe globally.
      if LC_ALL=C grep -q $'\032' "$GITREPO/$rel" 2>/dev/null; then
        tr -d '\032' < "$GITREPO/$rel" > "$GITREPO/$rel.__no1a" \
          && mv "$GITREPO/$rel.__no1a" "$GITREPO/$rel"
        __ctrlz=$((__ctrlz+1))
      fi
      n=$((n+1))
    else
      missing=$((missing+1))
      [ "$MODE" = patched ] && echo "$rel" >> "$FROZEN"
    fi
  done < <(SCOPE="$copy_scope" all_files)
  [ "$__ctrlz" != 0 ]   && log "stripped Ctrl-Z (0x1A) EOF marker from $__ctrlz file(s)"
  [ "$__outside" != 0 ] && log "froze $__outside outside-tree file(s) (path starts with '../'); hunks lifted verbatim"
  sort -u "$FROZEN" -o "$FROZEN"
  log "copied $n files ($missing referenced files absent in tree)"
  [ -s "$FROZEN" ] && log "frozen (absent/deleted/outside-tree, carried verbatim): $(paste -sd' ' "$FROZEN")"

  # 2. In patched mode, run the WHOLE stack BACKWARD to recover the base. Each
  #    patch is reversed as a unit when it can be; any file segment that won't
  #    invert (deleted, or clobbered by a later module overlay like haxm's
  #    minnt\v86) is "frozen": left as-is and later carried verbatim. Freezing
  #    is global, so earlier patches skip an already-frozen file too.
  if [ "$MODE" = patched ]; then
    log "reverse-applying the full patch stack to recover base..."
    local rev abs file frag fseg
    while IFS= read -r rev; do
      abs=$(printf '%s' "$rev" | cut -f4)
      frag=$(mktemp); patch_filter "$abs" drop "$FROZEN" > "$frag"
      if [ ! -s "$frag" ]; then rm -f "$frag"; continue; fi
      if try_reverse "$frag"; then rm -f "$frag"; continue; fi
      # Whole-patch reverse failed -> isolate the offending file(s).
      while IFS= read -r file; do
        [ -n "$file" ] || continue
        grep -qxF "$file" "$FROZEN" && continue
        fseg=$(mktemp); patch_filter "$abs" keep <(printf '%s\n' "$file") > "$fseg"
        if ! try_reverse "$fseg"; then
          echo "$file" >> "$FROZEN"
          log "froze (cannot invert from built tree): $file  [${abs#$PATCHROOT/}]"
        fi
        rm -f "$fseg"
      done < <(files_in_patch "$frag")
      rm -f "$frag"
    done < <(SCOPE=all order | tac)
    sort -u "$FROZEN" -o "$FROZEN"
    # Files created purely by a patch are now empty; drop them so base lacks them.
    find "$GITREPO" -type f ! -path '*/.git/*' -empty -print -delete | while IFS= read -r e; do
      log "removed empty (patch-created) file: ${e#$GITREPO/}"
    done
  fi

  local nfrozen; nfrozen=$(wc -l < "$FROZEN" | tr -d ' ')
  log "base recovered; $nfrozen frozen file(s) will be carried verbatim"

  # 2b. Decide and enforce a uniform tree EOL BEFORE the base commit so every
  #     later commit's git-native diff (git show / git log -p) reads as a
  #     targeted change instead of a whole-file rewrite. Without this, any
  #     mismatch between pristine-source EOL and patch-tool output EOL becomes
  #     visible in git as an "all lines removed + all lines re-added" delta.
  decide_tree_eol "$GITREPO"
  log "tree EOL convention = $TREE_EOL (override with GP_EOL=lf|crlf)"
  normalize_tree_eol "$GITREPO"

  # 3. Initialise git and commit the base.
  git_q init -q
  git_q config user.name  "gitpatch" >/dev/null
  git_q config user.email "gitpatch@localhost" >/dev/null
  git_q config core.autocrlf false >/dev/null
  git_q config core.safecrlf false >/dev/null
  # Belt-and-braces: mark ALL files as -text so Git-for-Windows can't apply
  # CRLF<->LF translation even if the user's global core.autocrlf overrides
  # the local one. Without this, a CRLF source file may enter git as an LF
  # blob; regenerated patches then encode line counts that match .patchsrc
  # but not the pristine tree the autobuild patches, giving stack-wide fuzz.
  printf '%s\n' '* -text' > "$GITREPO/.gitattributes"
  git_q add -A
  git_q commit -q -m "base: pristine (post-setup) source" --allow-empty

  # Sanity check: any file where the working-tree bytes differ from the
  # committed blob means something normalised on commit (typically CRLF<->LF).
  # Sample tracked files and NAME the offenders so the user can act.
  local __cksum_fail=0 __rel __wt __blob
  while IFS= read -r __rel; do
    __wt=$(git_q hash-object -- "$__rel" 2>/dev/null)   || continue
    __blob=$(git_q rev-parse "HEAD:$__rel" 2>/dev/null) || continue
    if [ "$__wt" != "$__blob" ]; then
      __cksum_fail=$((__cksum_fail+1))
      [ "$__cksum_fail" -le 3 ] && log "  DIFFERS on commit: $__rel  (wt=$__wt blob=$__blob)"
    fi
  done < <(git_q ls-files | head -50)
  if [ "$__cksum_fail" != 0 ]; then
    log "WARNING: $__cksum_fail of the first 50 tracked file(s) had bytes normalised on commit."
    log "         Regenerated patches may drift vs. your autobuild's source tree."
    log "         Check: git config --show-origin --get-all core.autocrlf core.eol"
  fi

  # Persist metadata under .git (untracked). Save the original of any patch that
  # has a frozen file, so generate can lift that file's hunk verbatim.
  local GPMETA="$GITREPO/.git/gitpatch"
  mkdir -p "$GPMETA/orig"
  cp "$FROZEN" "$GPMETA/frozen"
  if [ "$nfrozen" != 0 ]; then
    while IFS=$'\t' read -r target tag name abs; do
      if [ -n "$(patch_filter "$abs" keep "$FROZEN")" ]; then
        mkdir -p "$GPMETA/orig/$(dirname "$target")"
        cp "$abs" "$GPMETA/orig/$target"
      fi
    done < <(order)
  fi

  # 4. Replay every patch FORWARD, one commit each, carrying metadata trailers.
  log "replaying patches forward (one commit each)..."
  local count=0
  while IFS=$'\t' read -r target tag name abs; do
    # A patch whose files are ALL frozen has nothing left to apply: generate
    # will lift its hunks verbatim from the saved original. It still needs a
    # commit carrying the Target: trailer, so record an empty one rather than
    # treating the missing diff as an error. No current patch hits this; the
    # former experimental/hyperv/minnt/build.patch did, because its only file,
    # mvdm\v86\dirs, was clobbered by haxm's overlay and could not be inverted.
    local all_frozen=0
    if [ -s "$FROZEN" ] && [ -z "$(patch_filter "$abs" drop "$FROZEN")" ]; then
      all_frozen=1
      log "  $tag/$name: all files frozen, recording an empty commit (hunks carried verbatim)"
    fi
    if ! apply_forward "$abs" "$GITREPO" "$FROZEN"; then
      log "forward-apply FAILED for ${abs#$PATCHROOT/} (target $target)"
      # Roll the worktree back to the last good commit so the per-file dry
      # runs below report the real mismatch instead of the half-applied mess.
      git_q checkout -q -- . 2>/dev/null || true
      git_q clean -qfd 2>/dev/null || true
      diagnose_apply "$abs" "$GITREPO" "$FROZEN"
      die "forward-apply FAILED for $abs (target $target)
  A file marked ABSENT above exists in no pristine tree of this flavour. Either
  patch.cmd creates it outside the patches, by copying/renaming (e.g.
  experimental\\cvidc-new\\patch.cmd materialises mvdm\\softpc.new\\base\\cvidcnew
  before cvidc-new.patch edits it), or it belongs to the other repo layout
  (mvdm\\dpmi\\486\\*.asm is old-src only; check REPO=$REPO is right).
  --mode clean knows about neither. Use instead:
      $0 bootstrap --src <PRISTINE> --mode scratch --force
  which replays patch.cmd's prep steps and patches into a scratch tree first
  (see '$0 stage'), or --mode patched against an already-built tree."
    fi
    # Re-normalise the touched files so every patch commit stores blobs in the
    # same EOL as base. util/patch.exe preserves the patch's EOL (CRLF), GNU
    # patch silently strips CR -- normalising here isolates the tool's choice
    # from the git history.
    while IFS= read -r __rel; do
      [ -n "$__rel" ] || continue
      normalize_file_eol "$GITREPO/$__rel"
    done < <(files_in_patch "$abs")
    git_q add -A
    # If forward-apply produced no diff, the tree is stuck in the built state:
    # nearly always because the reverse-apply of THIS patch silently no-op'd
    # (e.g. patch tool returned 0 without touching the file). Fail with a
    # message that says which patch and where to look, not just "nothing to
    # commit, working tree clean".
    if [ "$all_frozen" = 0 ] && git_q diff --cached --quiet; then
      local __first; __first=$(files_in_patch "$abs" | head -1)
      die "forward-apply of $target produced NO diff.
  This usually means the earlier reverse-apply of this patch silently no-op'd:
  the base tree still has this patch's changes on top, so forward-apply says
  'already applied' and stages nothing.
  Check the previous state:   git -C $GITREPO log --oneline
  Inspect one target file:    git -C $GITREPO show HEAD:$__first
  Compare with the built src: diff -u $SRC/$__first $GITREPO/$__first | head -30"
    fi
    local filelist; filelist=$(files_in_patch "$abs" | paste -sd';' -)
    local pstyle; pstyle=$(patch_style "$abs")
    local peol=lf; if grep -q $'\r' "$abs"; then peol=crlf; fi
    # Subject = "<tag>/<name>" so it is unique and self-describing in git log
    # (a bare basename like "ccpu" exists in both common and minnt). Target: is
    # still the authoritative key generate uses.
    local __empty=""; [ "$all_frozen" = 1 ] && __empty="--allow-empty"
    git_q commit -q $__empty -F - <<EOF
$tag/$name

Target: $target
Repo: $tag
Patchset: $name
Style: $pstyle
Eol: $peol
Files: $filelist
EOF
    count=$((count+1))
    # Progress every 10 commits so a stall is visible.
    [ $((count % 10)) = 0 ] && log "  forward-apply: $count patches committed (last: $tag/$name)"
  done < <(order)
  log "done: base + $count patch commits in $GITREPO"
  log "next: review history with 'git -C $GITREPO log --oneline', then '$0 generate' to round-trip."
}

# --- subcommand: generate ---------------------------------------------------
cmd_generate() {
  local DEST="$PATCHROOT" CHECK=0
  while [ $# -gt 0 ]; do
    case "$1" in
      --dest) DEST="$2"; shift 2;;
      --check) CHECK=1; shift;;
      *) die "generate: unknown arg $1";;
    esac
  done
  [ -d "$GITREPO/.git" ] || die "generate: no git repo at $GITREPO (run bootstrap first)"
  local GPMETA="$GITREPO/.git/gitpatch"

  # Walk commits oldest->newest (skip the base commit = root).
  local commits; commits=$(git_q rev-list --reverse HEAD)
  local base; base=$(git_q rev-list --max-parents=0 HEAD)

  # Group consecutive commits sharing the same Target into one output patch.
  local prev_target="" group_first="" group_last="" written=0
  flush_group() {
    [ -n "$prev_target" ] || return 0
    local target="$prev_target"
    local parent; parent=$(git_q rev-parse "$group_first^")
    local out="$DEST/$target"
    mkdir -p "$(dirname "$out")"
    # Pick the line-ending convention: match the existing patch if present,
    # else the GP_EOL default (lf). GNU diff emits LF on its structural lines;
    # we normalise the whole file to one convention so CRLF originals stay
    # byte-identical.
    # Style/EOL come from the commit trailers (recorded at bootstrap), so
    # regeneration is fully reproducible from git even with the old .patch files
    # deleted. Fall back to the existing file, then to env defaults.
    local eol style
    eol=$(trailer "$group_first" Eol)
    style=$(trailer "$group_first" Style)
    if [ -z "$eol$style" ] && [ -f "$out" ]; then
      if head -c 1000000 "$out" | grep -q $'\r'; then eol=crlf; else eol=lf; fi
      style=$(patch_style "$out")
    fi
    local body; body=$(mktemp)
    # File order: use the Files: trailer of the first commit if present, else
    # fall back to git's name order across the whole group.
    local files
    files=$(trailer "$group_first" Files | tr ';' '\n' | sed '/^$/d')
    if [ -z "$files" ]; then
      files=$(git_q diff --name-only "$parent" "$group_last")
    fi
    # A file may appear as several segments in the original patch (e.g.
    # wow32.patch lists wudlg.h twice). git captures all of a file's changes in
    # one diff, so emit each file once -- keep first-seen order, drop repeats.
    files=$(printf '%s\n' "$files" | awk 'NF && !seen[$0]++')
    # Brand-new patch (no trailer, no existing file):
    #   1. Explicit GP_EOL wins (user override).
    #   2. Else sniff the first tracked file's blob in git — a Windows/CRLF
    #      checkout produces a CRLF patch, a Unix/LF checkout produces LF.
    #   3. Else fall back to crlf (matches the NT source convention).
    [ -z "$eol" ] && [ -n "${GP_EOL:-}" ] && eol="$GP_EOL"
    if [ -z "$eol" ]; then
      local __sniff
      __sniff=$(printf '%s\n' "$files" | awk 'NF{print;exit}')
      if [ -n "$__sniff" ] && git_q cat-file -e "$group_last:$__sniff" 2>/dev/null; then
        if git_q show "$group_last:$__sniff" | head -c 100000 | grep -q $'\r'; then
          eol=crlf
        else
          eol=lf
        fi
      fi
    fi
    [ -n "$eol" ]   || eol="crlf"
    [ -n "$style" ] || style="${GP_STYLE:-minus}"
    local rel
    while IFS= read -r rel; do
      [ -n "$rel" ] || continue
      if grep -qxF "$rel" "$GPMETA/frozen" 2>/dev/null; then
        # Frozen file: not in git (patched then deleted). Lift its hunk verbatim
        # from the saved original patch so the regenerated patch is unchanged.
        local orig="$GPMETA/orig/$target"
        [ -f "$orig" ] && patch_filter "$orig" keep <(printf '%s\n' "$rel") >> "$body"
        continue
      fi
      local old new
      old=$(mktemp); new=$(mktemp)
      git_q cat-file -e "$parent:$rel" 2>/dev/null     && git_q show "$parent:$rel"     > "$old" || : > "$old"
      git_q cat-file -e "$group_last:$rel" 2>/dev/null && git_q show "$group_last:$rel" > "$new" || : > "$new"
      # Force both sides to the target patch's EOL before diffing. Without this,
      # committing an LF edit against a CRLF base (typical when a file is copied
      # into the repo from a Windows source but edited on Unix) makes diff see
      # every line as changed and blows up the patch into a whole-file rewrite.
      # native = user asked to keep bytes as-is; skip.
      case "$eol" in
        crlf) sed -i -e 's/\r$//' -e 's/$/\r/' "$old" "$new" ;;
        lf)   sed -i -e 's/\r$//'              "$old" "$new" ;;
      esac
      if ! cmp -s "$old" "$new"; then
        emit_header "$rel" "$style" >> "$body"
        "$DIFFBIN" --normal "$old" "$new" >> "$body" || true
      fi
      rm -f "$old" "$new"
    done <<< "$files"
    case "$eol" in
      crlf) sed -e 's/\r$//' -e 's/$/\r/' "$body" > "$out" ;;
      lf)   sed -e 's/\r$//' "$body" > "$out" ;;
      *)    cp "$body" "$out" ;;   # native: no EOL normalisation
    esac
    rm -f "$body"
    written=$((written+1))
  }

  local c target
  for c in $commits; do
    [ "$c" = "$base" ] && continue
    target=$(trailer "$c" Target)
    [ -n "$target" ] || die "commit $c has no Target: trailer (not produced by bootstrap?)"
    if [ "$target" = "$prev_target" ]; then
      group_last="$c"
    else
      flush_group
      prev_target="$target"; group_first="$c"; group_last="$c"
    fi
  done
  flush_group
  log "generated $written patch file(s) under $DEST"

  [ "$CHECK" = 1 ] && cmd_verify --dest "$DEST"
  return 0
}

# --- subcommand: verify -----------------------------------------------------
# Apply the (regenerated) patches in order onto the base tree and confirm the
# result matches git HEAD exactly. This is the correctness guarantee.
cmd_verify() {
  local DEST_DIR="$PATCHROOT"
  while [ $# -gt 0 ]; do
    case "$1" in --dest) DEST_DIR="$2"; shift 2;; *) die "verify: unknown arg $1";; esac
  done
  [ -d "$GITREPO/.git" ] || die "verify: no git repo at $GITREPO"
  local GPMETA="$GITREPO/.git/gitpatch"
  local frozen=""; [ -f "$GPMETA/frozen" ] && frozen="$GPMETA/frozen"
  local tmp; tmp=$(mktemp -d)
  local base; base=$(git_q rev-list --max-parents=0 HEAD)
  git_q archive "$base" | tar -x -C "$tmp"
  # apply_forward aligns the patch's content bytes to $TREE_EOL; without this
  # the variable is unset here and CRLF patches are fed verbatim at an LF base
  # (or vice versa), so every single hunk mismatches. Decide it from the base
  # we just extracted -- on the usual all-CRLF tree this changes nothing.
  decide_tree_eol "$tmp"

  # Apply the regenerated patches in the order the commits sit in git history,
  # each Target once. Driving this from the commits (not from order()) keeps
  # verify consistent with whatever scope was bootstrapped.
  local fail=0 c target
  local targets
  targets=$(for c in $(git_q rev-list --reverse HEAD); do
              [ "$c" = "$base" ] && continue
              trailer "$c" Target
            done | awk '!seen[$0]++')
  while IFS= read -r target; do
    [ -n "$target" ] || continue
    local pf="$DEST_DIR/$target"
    [ -f "$pf" ] || { log "verify: missing generated patch $target"; fail=1; continue; }
    if ! apply_forward "$pf" "$tmp" "$frozen"; then
      log "verify: FAILED to apply $target"; fail=1
    fi
  done <<< "$targets"

  find "$tmp" -type f -empty -delete
  local head; head=$(mktemp -d)
  git_q archive HEAD | tar -x -C "$head"

  if diff -r -q "$head" "$tmp" >/dev/null 2>&1; then
    log "verify: OK - regenerated patches reproduce git HEAD exactly"
  else
    log "verify: MISMATCH between regenerated result and git HEAD:"
    diff -r "$head" "$tmp" | sed 's/^/  /' >&2 || true
    fail=1
  fi
  rm -rf "$tmp" "$head"
  [ "$fail" = 0 ] || die "verify: FAILED"
}

# --- subcommand: newfiles ---------------------------------------------------
# List files committed in HEAD that do NOT exist in a pristine source tree.
# These are the "shipped as-is" new files that must be released as plain files
# (they are not, and cannot be, represented as normal-diff patches).
cmd_newfiles() {
  local SRC=""
  while [ $# -gt 0 ]; do
    case "$1" in --src) SRC="$2"; shift 2;; *) die "newfiles: unknown arg $1";; esac
  done
  [ -n "$SRC" ] || die "newfiles: --src DIR (pristine, UNpatched source tree) required"
  [ -d "$GITREPO/.git" ] || die "newfiles: no git repo at $GITREPO"
  git_q ls-tree -r --name-only HEAD | while IFS= read -r rel; do
    # Skip gitpatch-internal files that live in the repo but aren't source.
    [ "$rel" = ".gitattributes" ] && continue
    [ -f "$SRC/$rel" ] || echo "$rel"
  done
}

# --- subcommand: add-source -------------------------------------------------
# Bring one or more not-yet-patched original files into the repo and fold them
# into the BASE commit, so a following commit that edits them generates as a
# normal modification patch. Use this before writing a patch for a file no
# existing patch touches (so it isn't yet in .patchsrc).
#   gitpatch.sh add-source --src DIR mvdm/.../foo.c [mvdm/.../bar.c ...]
cmd_add_source() {
  local SRC="" ; local files=""
  while [ $# -gt 0 ]; do
    case "$1" in
      --src) SRC="$2"; shift 2;;
      --*) die "add-source: unknown option $1";;
      *) files="$files$1"$'\n'; shift;;
    esac
  done
  [ -d "$GITREPO/.git" ] || die "add-source: no git repo at $GITREPO (run bootstrap first)"
  [ -n "$SRC" ] || die "add-source: --src DIR required (the source tree, same as bootstrap)"
  [ -d "$SRC" ] || die "add-source: source dir not found: $SRC"
  [ -n "$files" ] || die "add-source: at least one file path required (e.g. mvdm/softpc.new/host/src/foo.c)"
  # We rebase onto the base commit, which needs a clean working tree.
  if [ -n "$(git_q status --porcelain)" ]; then
    die "add-source: working tree at $GITREPO is not clean.
  Commit or stash your changes first (add-source folds into the base commit,
  which requires a clean tree)."
  fi
  local base; base=$(git_q rev-list --max-parents=0 HEAD)
  # Match the tree's EOL convention so the imported blob doesn't diverge from
  # user edits or from other patch commits' bytes. GP_EOL wins; otherwise
  # sniff a tracked blob (a CRLF-committed tree gives crlf, LF gives lf).
  if [ -n "${GP_EOL:-}" ]; then
    TREE_EOL="$GP_EOL"
  else
    TREE_EOL=""
    local __probe
    while IFS= read -r __probe; do
      [ -n "$__probe" ] || continue
      case "$__probe" in .gitattributes|.gitignore) continue;; esac
      if git_q show "HEAD:$__probe" 2>/dev/null | head -c 100000 | LC_ALL=C grep -q $'\r'; then
        TREE_EOL=crlf
      else
        TREE_EOL=lf
      fi
      break
    done < <(git_q ls-files)
    [ -n "$TREE_EOL" ] || TREE_EOL=crlf
  fi
  local f rel staged=0 __added=""
  while IFS= read -r f; do
    [ -n "$f" ] || continue
    # forgive Windows-style / prefixed paths -> -p2 relative path
    rel=$(printf '%s\n' "$f" | tr '\\' '/' | sed -e 's#^\./##' -e 's#^NT4/private/##' -e 's#^nt/private/##')
    if git_q cat-file -e "HEAD:$rel" 2>/dev/null; then
      log "add-source: already in repo, skipping: $rel"; continue
    fi
    [ -f "$SRC/$rel" ] || die "add-source: not found in source tree: $SRC/$rel"
    mkdir -p "$GITREPO/$(dirname "$rel")"
    cp -p "$SRC/$rel" "$GITREPO/$rel"
    # Strip DOS EOF marker (bootstrap does this for the initial import).
    if LC_ALL=C grep -q $'\032' "$GITREPO/$rel" 2>/dev/null; then
      tr -d '\032' < "$GITREPO/$rel" > "$GITREPO/$rel.__no1a" \
        && mv "$GITREPO/$rel.__no1a" "$GITREPO/$rel"
    fi
    normalize_file_eol "$GITREPO/$rel"
    git_q add -- "$rel"
    # Sanity check: working-tree bytes must match the staged blob. If they
    # don't, git has silently re-normalised (autocrlf / global gitattributes /
    # Git-for-Windows quirk) and the tree copy would drift from the base blob.
    local __wt __blob
    __wt=$(git_q hash-object -- "$rel" 2>/dev/null || true)
    __blob=$(git_q ls-files -s -- "$rel" | awk '{print $2}')
    if [ -n "$__wt" ] && [ -n "$__blob" ] && [ "$__wt" != "$__blob" ]; then
      git_q reset -q -- "$rel" >/dev/null 2>&1 || true
      die "add-source: git normalised $rel on staging (wt=$__wt blob=$__blob).
  Check: git config --show-origin --get-all core.autocrlf core.eol
  Make sure the local repo has core.autocrlf=false and .gitattributes '* -text' is committed."
    fi
    staged=1
    __added="$__added$rel"$'\n'
    log "add-source: staged pristine $rel (eol=$TREE_EOL)"
  done <<< "$files"
  [ "$staged" = 1 ] || { log "add-source: nothing new to add"; return 0; }
  git_q commit -q --fixup="$base"
  if ! GIT_SEQUENCE_EDITOR=true GIT_EDITOR=true \
       git -C "$GITREPO" rebase -i --autosquash --root >/dev/null 2>&1; then
    git -C "$GITREPO" rebase --abort >/dev/null 2>&1 || true
    die "add-source: failed to fold into the base commit (rebase aborted; tree unchanged)."
  fi
  # Post-rebase sanity check: base commit's blob for each added file must
  # still match the working tree. A rebase can re-normalise if attributes
  # aren't yet applied at base -- warn loudly if so.
  local __post
  while IFS= read -r __post; do
    [ -n "$__post" ] || continue
    local __wt2 __blob2
    __wt2=$(git_q hash-object -- "$__post" 2>/dev/null || true)
    __blob2=$(git_q rev-parse "HEAD:$__post" 2>/dev/null || true)
    if [ -n "$__wt2" ] && [ -n "$__blob2" ] && [ "$__wt2" != "$__blob2" ]; then
      log "WARNING: base commit's blob for $__post differs from working tree."
      log "         Future edits will diff as whole-file rewrites."
      log "         Check .gitattributes ('* -text') is committed at base."
    fi
  done <<< "$__added"
  log "add-source: folded into base. Now edit the file(s) and commit your change"
  log "  with Target:/Repo:/Patchset: trailers, then run 'generate'."
}

# --- subcommand: reflow -----------------------------------------------------
# Re-order git commits so their sequence matches the canonical apply order
# (common -> repo -> cvidc-new -> haxm -> adlib -> vesa). Use after you commit
# a new patch that belongs to an earlier tier than what currently sits at HEAD
# (e.g. a Repo: minnt patch made on top of experimental commits): the diff
# recorded on that commit was computed against the wrong base, so its emitted
# .patch would misapply. Reflow rebases the history so each commit's Repo:
# trailer matches its position, and the later commits' diffs recompute against
# the newly-inserted state.
#   gitpatch.sh reflow
# Bails out on merge conflicts -- the user resolves and runs
# `git rebase --continue` inside .patchsrc, same as any git rebase.
cmd_reflow() {
  [ -d "$GITREPO/.git" ] || die "reflow: no git repo at $GITREPO (run bootstrap first)"
  if [ -n "$(git_q status --porcelain)" ]; then
    die "reflow: working tree not clean; commit or stash first."
  fi
  local base; base=$(git_q rev-list --max-parents=0 HEAD)

  # Canonical order from order(): "TARGET\tTAG\tNAME\tABS". We give every
  # Target a rank based on its position in this list -- sorting commits by
  # Target-rank (rather than only Tier-rank) puts all commits sharing a
  # Target contiguously in the exact position the .patch file is meant to
  # apply. That in turn is what makes generate emit one file per Target
  # (no last-write-wins overwrite when two commits share a Target).
  local target_order; target_order=$(order | cut -f1)
  [ -n "$target_order" ] || die "reflow: canonical order() emitted nothing -- check PATCHROOT."

  # Assign each commit its (target-rank, tier-rank, original-position) key.
  # target-rank: from $target_order (unknown Targets -> 9999).
  # tier-rank:   from the tier's first appearance in order() (fallback for
  #              commits whose Target file isn't listed yet -- e.g. a brand-
  #              new patch whose .patch hasn't been created).
  local tier_order; tier_order=$(order | awk -F'\t' '!seen[$2]++ { print $2 }')
  local plan; plan=$(mktemp)
  local pos=0 __untagged=0
  while IFS= read -r sha; do
    pos=$((pos+1))
    local tier target
    tier=$(trailer "$sha" Repo | tr -d '\r ')
    target=$(trailer "$sha" Target | tr -d '\r ')
    if [ -z "$tier" ] && [ -z "$target" ]; then
      __untagged=$((__untagged+1))
      log "  reflow: WARNING commit ${sha:0:10} has no Repo:/Target: trailer -- treated as untagged (sorts last)"
      tier='(untagged)'; target='(untagged)'
    fi
    printf '%s\t%s\t%s\t%d\n' "$sha" "${tier:-(untagged)}" "${target:-(untagged)}" "$pos" >> "$plan"
  done < <(git_q rev-list --reverse "$base..HEAD")

  if [ ! -s "$plan" ]; then
    log "reflow: no patch commits after base -- nothing to do."; rm -f "$plan"; return 0
  fi

  local sorted; sorted=$(mktemp)
  awk -F'\t' -v tao="$target_order" -v tio="$tier_order" '
    BEGIN {
      n = split(tao, ta, "\n"); for (i=1; i<=n; i++) if (ta[i]!="") tar[ta[i]] = i
      m = split(tio, ti, "\n"); for (i=1; i<=m; i++) if (ti[i]!="") tir[ti[i]] = i
    }
    { sha=$1; tier=$2; tgt=$3; pos=$4
      trank = (tgt  in tar) ? tar[tgt]  : 9999
      krank = (tier in tir) ? tir[tier] : 9999
      # Primary: target rank (contiguous same-Target commits).
      # Secondary: tier rank (fallback for Targets not in order() yet).
      # Tertiary: original position (stable within group).
      printf "%05d\t%05d\t%08d\t%s\t%s\t%s\n", trank, krank, pos, sha, tier, tgt
    }
  ' "$plan" | sort -k1,1n -k2,2n -k3,3n > "$sorted"

  local orig_seq new_seq
  orig_seq=$(cut -f1 "$plan")
  new_seq=$(cut -f4 "$sorted")
  if [ "$orig_seq" = "$new_seq" ]; then
    log "reflow: history already in canonical order ($(wc -l < "$plan" | tr -d ' ') commits)."
    rm -f "$plan" "$sorted"
    return 0
  fi

  log "reflow: reordering $(wc -l < "$plan" | tr -d ' ') commits to canonical Target order."
  log "  planned order (Target / original-position / sha):"
  awk -F'\t' '{ printf "    %-50s pos %s  %s\n", $6, $3+0, substr($4,1,10) }' "$sorted" >&2

  # Compose the rebase todo file and run `rebase -i` with a canned editor.
  local todo; todo=$(mktemp)
  while IFS= read -r sha; do
    printf 'pick %s\n' "$sha" >> "$todo"
  done < <(cut -f4 "$sorted")

  # Save a rescue ref so the user can always get back if a conflict resolution
  # goes sideways.
  git_q update-ref refs/gitpatch/reflow-pre HEAD

  local rc=0
  GIT_SEQUENCE_EDITOR="cp '$todo'" GIT_EDITOR=true \
    git -C "$GITREPO" rebase -i "$base" >/dev/null 2>&1 || rc=$?
  rm -f "$plan" "$sorted" "$todo"

  if [ "$rc" != 0 ]; then
    log "reflow: rebase stopped with conflicts."
    log "  resolve them inside $GITREPO, then: git rebase --continue"
    log "  or roll back with: git reset --hard refs/gitpatch/reflow-pre"
    exit "$rc"
  fi
  log "reflow: done. Regenerate with '$0 generate --check'."
  log "  (pre-reflow tip saved at refs/gitpatch/reflow-pre; delete when satisfied:"
  log "   git -C $GITREPO update-ref -d refs/gitpatch/reflow-pre)"
}

# --- dispatch ---------------------------------------------------------------
[ $# -ge 1 ] || die "usage: $0 {order|files|stage|bootstrap|generate|verify|newfiles|add-source|reflow} [opts]"
cmd="$1"; shift
case "$cmd" in
  order)      order ;;
  files)      all_files ;;
  stage)      cmd_stage "$@" ;;
  bootstrap)  cmd_bootstrap "$@" ;;
  generate)   cmd_generate "$@" ;;
  verify)     cmd_verify "$@" ;;
  newfiles)   cmd_newfiles "$@" ;;
  add-source) cmd_add_source "$@" ;;
  reflow)     cmd_reflow "$@" ;;
  *) die "unknown subcommand: $cmd" ;;
esac
