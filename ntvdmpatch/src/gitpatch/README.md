# gitpatch — maintain the NTVDM patch sets through git

The `.patch` files in `patches/` and `experimental/` are line-numbered
**normal (ed-style) diffs**. That format is deliberate: it embeds almost none
of the original (non-shippable) Microsoft source, keeping the patches small and
licence-clean. The price is that every patch encodes **absolute line numbers**
computed against the state produced by *all earlier patches*. Edit one early
patch and every later patch that touches the same file silently rots — which is
exactly the maintenance pain this tool removes.

**Idea:** make git the source of truth. Replay the existing patches into a
linear git history (one commit per patch), edit code there, and **regenerate**
the `.patch` files deterministically. Line numbers stop being something you
maintain — they become a generated artifact of *pristine source + ordered
commits*.

```
   pristine NT source  ──bootstrap──►  git history (1 commit / patch)
                                              │  you edit / rebase / add commits
                                              ▼
                          generate  ──►  patches/*.patch  (regenerated)
                                              │
                                         verify  ──►  apply == git HEAD ?
```

Nothing about the distribution model changes: the git working repo is private
(it contains original source); only the regenerated `.patch` files ship.

---

## Requirements

* **git**
* **GNU patch, diff, sed, awk, coreutils** — a normal POSIX environment.
  * On **Windows**, install *Git for Windows* and run everything from its
    **Git Bash** shell. It bundles all of the above (patch 2.7, diff, sed, awk).
    Works on Windows 7 and up. No separate install needed.
  * On **Linux**, it just works.

The bundled `util/patch.exe` / `util/sed.exe` are still used by the normal
`patch.cmd` build flow; gitpatch uses the Git Bash tools instead, so the two
don't interfere.

---

## One-time bootstrap

You need a **source tree** (`BASEPATH` — e.g. `…\nt\private` or
`…\minnt\base`). Two ways to provide the base state:

### Recommended: from your already-patched tree (`--mode patched`)

You always have a working, fully-patched tree after a build. gitpatch runs the
existing patches **backwards** (`patch -R`, reverse order) to recover the exact
pre-patch base — so you don't have to reproduce any of the setup steps (the
DPMI swap, the cvidc `sed`, the header copies). This is the most robust mode.

```bash
cd ntvdmpatch
bash src/gitpatch/gitpatch.sh bootstrap --src "/m/bld/wk/minnt/base" --mode patched
```

It reverses the **whole** patch stack to find the base, then by default replays
**every** patch — `patches/common`, `patches/<repo>`, and `experimental/*` — as
managed commits. This is the right default: experimental patches edit some of the
same files as the core patches, so they must be regenerated together or editing a
core patch would silently break a later experimental one (see *Scope* for why).
Files that can't be inverted from a built tree are auto-frozen and logged. Use
`--scope core` if you ever want only the `patches/` subset.

### From nothing but a clean tree (`--mode scratch`)

If all you have is a tree that had `minnt\prepare.cmd` + `minnt\patch.cmd`
(steps 3–4 of `doc/minnt.txt`) run but **not** `ntvdmpatch\patch.cmd`, use
`--mode scratch`:

```bash
bash src/gitpatch/gitpatch.sh bootstrap --src "/m/bld/wk/minnt/base" --mode scratch
```

This first **stages** a fully-patched tree next to `.patchsrc` (at
`.patchsrc.staged`, override with `GP_STAGE_DIR`) by replaying `patch.cmd` end
to end — the prep file surgery *and* the patches — and then bootstraps from it
exactly as `--mode patched` would. The only inputs are the ntvdmpatch repo and
the clean tree; the staged tree is kept so you can inspect it (delete it when
done, or run `stage` yourself — see *Prep steps*).

### Alternative: `--mode clean`

`--mode clean` takes the tree as given and replays only the `.patch` files, with
no reverse step and **no prep steps**. That works for `--scope core` on a tree
where the setup has already been done, but it cannot bootstrap the experimental
modules: `experimental/cvidc-new/patch.cmd` creates
`mvdm\softpc.new\base\cvidcnew` by copying files, so nothing in the tree
matches `cvidc-new.patch` and the replay stops with

```
gitpatch: forward-apply FAILED for …/experimental/cvidc-new/cvidc-new.patch
```

Use `--mode scratch` instead. (When a replay does fail, gitpatch now prints the
patch tool's own output, any rejects, and a per-file dry run marking which
target is `ABSENT from the source tree` — see *Diagnosing a failed replay*.)

Either way you end up with a git repo at `ntvdmpatch/.patchsrc`:

```bash
git -C .patchsrc log --oneline      # base + one commit per patch
```

> `.patchsrc/` and `.patchsrc.staged/` are in `ntvdmpatch/.gitignore` — they are
> private working state, not part of the project repo, and both are rebuildable
> from a clean tree at any time. Keep `.patchsrc` here rather than inside the
> pristine source tree: `stage`/`bootstrap` copy `--src` wholesale, so a repo
> nested under the tree would be copied into the staged tree and would skew the
> EOL sniffing.

Immediately confirm the round-trip is faithful:

```bash
bash src/gitpatch/gitpatch.sh generate --check
```

`--check` regenerates every `.patch` and then applies the regenerated set to the
base, asserting the result equals git HEAD **exactly**. Use `git status` /
`git diff` in `ntvdmpatch` to see whether any regenerated `.patch` changed
versus what you had (for LF patches it should be byte-identical; see *Line
endings* below).

> **`--check` is not a dry run.** Despite the name it *writes* every `.patch`
> file first and only then verifies; the check is on the result, not instead of
> it. Run it on a clean working tree so `git diff` shows you exactly what the
> regeneration changed, and `git checkout -- patches/ experimental/` if you do
> not want to keep it. Two kinds of difference are normal and harmless: hunk
> anchors move (`835a855,879` becomes `831a851,875` for the same insertion —
> that is the whole point of the tool) and header lines lose a stray trailing
> space. A content difference beyond that is worth reading before committing.

---

## Daily workflow

1. **Edit the code in the git repo**, grouped however the change belongs:

   ```bash
   cd .patchsrc
   # fix a bug that belongs to an existing patchset (commit subjects are
   # "<repo>/<name>", e.g. minnt/ega_panning):
   $EDITOR mvdm/softpc.new/host/src/nt_ega.c
   # find the target commit by its patchset, make a fixup against it, fold in:
   sha=$(git log --format=%H --grep='^Patchset: ega_panning$' -1)
   git commit -a --fixup="$sha"
   git rebase -i --autosquash --root            # --root = replay from the base commit
   ```

   `--root` rebases the whole patch history (simplest, always works). To replay
   only from the target instead, use `"$sha^"` (the commit before it) in place of
   `--root`. Autosquash matches by the `fixup!` subject git wrote, so use
   `--fixup=<sha>` rather than hand-typing `fixup! <name>` — the subjects are now
   `<repo>/<name>`, not the bare patchset name.

   To add a **new** patchset, make a normal commit and give it the trailers the
   generator reads (`Target` is authoritative — it's where the `.patch` is
   written):

   ```
   Add VESA linear framebuffer support

   Target: experimental/vesa/vesa.patch
   Repo: vesa
   Patchset: vesa
   ```

   `bootstrap` also records `Style:` (`minus` for `--- \private\` headers,
   `index` for `Index: nt/private/…` SVN-style) and `Eol:` (`lf`/`crlf`) on each
   commit, so the regenerated `.patch` reproduces the original's header style and
   line endings exactly — even when regenerated from scratch with the old files
   deleted. For a brand-new patchset add `Style:`/`Eol:` trailers if you want a
   non-default convention (defaults: `minus`; EOL is `GP_EOL` if set, else
   auto-sniffed from the file's blob in git — a Windows/CRLF checkout produces
   CRLF, a Unix/LF checkout produces LF — falling back to `crlf` when the sniff
   is inconclusive).

   If the new patch belongs to an *earlier* tier than what currently sits at
   HEAD (e.g. you commit a `Repo: minnt` patch after the experimental commits),
   run `reflow` before `generate` — see the reflow section below.

2. **Regenerate and verify:**

   ```bash
   cd ..
   bash src/gitpatch/gitpatch.sh generate --check
   ```

3. Commit the regenerated `.patch` files in the project repo as usual.

Because line numbers are recomputed from real tree states, editing an early
patch and having ten later patches shift is now a non-event: just regenerate.

## Patching a file no existing patch touches yet

The repo only contains files referenced by existing patches, so a not-yet-patched
original file isn't in `.patchsrc`. Its pristine content belongs in the **base**
commit (the base *is* "the original source"); your edit on top is then the patch.
`add-source` does the base part for you:

```bash
# 1. bring the original file in and fold it into the base commit
bash src/gitpatch/gitpatch.sh add-source --src "/m/bld/wk/minnt/base" \
     mvdm/softpc.new/host/src/newfile.c

# 2. edit it and commit as a (new or existing) patchset
cd .patchsrc
$EDITOR mvdm/softpc.new/host/src/newfile.c
git add mvdm/softpc.new/host/src/newfile.c
git commit -F - <<'EOF'
common/newfix

Target: patches/common/newfix.patch
Repo: common
Patchset: newfix
EOF
cd ..

# 3. generate
bash src/gitpatch/gitpatch.sh generate --check
```

`generate` then diffs `base → your commit` and emits a normal modification patch.
Notes:

* `add-source` copies the file from `--src` (use the same source tree you
  bootstrapped from; for an untouched file it's already pristine there), folds it
  into base via an autosquash rebase, and needs a **clean** working tree in
  `.patchsrc`. It skips files already in the repo.
* Do **not** make a separate "add the original file" commit yourself — every
  non-base commit must carry a `Target:` trailer or `generate` errors; only the
  base commit is skipped. That's exactly why `add-source` folds into base.
* **Creating a brand-new file** that doesn't exist in the NT source at all needs
  no `add-source`: just add the file in your patchset commit (step 2 only) and
  `generate` emits a `0a1,N` creation patch (like `ntstubs.c` / `j_c_lang.c`).
* This is a one-time step per file: once the `.patch` exists and is part of the
  build, a later `bootstrap` picks the file up automatically (it's now referenced
  by a patch). Generate before re-bootstrapping, or the manual commit is lost.

---

## Adding a patch in an *earlier* tier: `reflow`

The order of commits in the git history IS the apply order — `generate` diffs
each commit against its parent. A commit tagged `Repo: minnt` sitting *after*
`Repo: haxm/vesa/adlib` commits therefore records a diff computed against the
experimental state, not the minnt state, and the emitted `.patch` misapplies at
autobuild time.

That's exactly the situation when you commit a **new** patches/`<repo>` patch on
top of HEAD after bootstrap: the tail of history is already experimental. The
`reflow` subcommand fixes it:

```bash
cd .patchsrc
# ...you just committed a Repo: minnt patch on top of HEAD...
cd ..
bash src/gitpatch/gitpatch.sh reflow          # moves it between the last
                                              # minnt commit and the first
                                              # experimental commit
bash src/gitpatch/gitpatch.sh generate --check
```

What reflow does:

1. Reads every commit after base, extracts its `Repo:` trailer.
2. Uses `order()` (the canonical tier list for the current `REPO`/`SCOPE`) as
   the tier priority. Untagged commits sort to the end.
3. Stable-sorts: primary key = tier priority, secondary = original position
   (order within a tier is preserved).
4. If the sequence differs from the current one, runs `git rebase -i base` with
   a canned todo — same mechanism `--fixup` / `--autosquash` uses.
5. On conflict (e.g. a later experimental patch touches the same lines as your
   new one), it exits with instructions; resolve as with any git rebase and run
   `git rebase --continue`.
6. Saves `refs/gitpatch/reflow-pre` before touching history, so you can always
   `git reset --hard refs/gitpatch/reflow-pre` to abandon.

Reflow is a no-op when history is already in canonical order — safe to run
routinely after any hand-authored commit. It complements `--fixup` /
`--autosquash`: use those to fold a change into an *existing* commit, and
`reflow` when a **new** commit needs to slot into an earlier tier.

---

## New / "shipped-as-is" files

Some modules ship **whole new files** (e.g. the `cvidcnew` sources, VESA and
AdLib code). These are *not* — and cannot be — normal-diff patches; they're
plain files that the module's `patch.cmd` `xcopy`s into the tree. How they're
tracked:

* **The authoritative copies already live in the project repo** under
  `experimental/<module>/…` and ship from there. Nothing to change.
* In the gitpatch working repo, a new file appears **only if a patch later
  modifies it**. In that case its commit base is the as-shipped file (recovered
  by reverse-apply), and `generate` correctly emits just the *delta* — exactly
  like today's `cvidc-new.patch`. The shipped file itself is never turned into a
  patch.
* New files that are never patched simply aren't in the working repo — they're
  irrelevant to patch generation and ship verbatim from `experimental/<module>/`.

To **audit** the set so nothing is forgotten at release time:

```bash
# Lists files committed in HEAD that don't exist in a pristine tree —
# i.e. files that must be released as-is rather than as a patch.
bash src/gitpatch/gitpatch.sh newfiles --src "/c/.../pristine/nt/private"
```

This catches the dangerous case (a file you *think* is patched but is actually
new, which would otherwise generate a bogus full-file patch against an empty
base). The complete as-is payload for a release is the contents of the
`experimental/<module>/` staging trees (their non-`.patch`, non-`patch.cmd`
files); `newfiles` is the cross-check, not the inventory.

---

## Scope, and how the full stack is reversed

A fully-built tree is `base + common + <repo> + all experimental (+ post-patch
file surgery)`. To recover the base, bootstrap **always reverses the whole stack
top-to-bottom in patched mode**, regardless of `--scope`. This matters even if
you only want the core patches: an experimental change left sitting on top of,
say, `monitor.patch`'s files would make `monitor.patch`'s own reverse mismatch.
So the reverse peels *everything*; `--scope` then controls only which patches are
**replayed as managed commits**:

* `--scope all` (default) — replay `patches/common`, `patches/<repo>` **and**
  `experimental/*`. This keeps the whole set consistent: a core patch and an
  experimental patch often edit the same file (the experimental one applies on
  top), so they share line-number state. If only the core patch were managed,
  regenerating it would shift lines and silently break the hand-maintained
  experimental patch. Managing both means one `generate` re-flows them together.
* `--scope core` — replay only `patches/common` + `patches/<repo>`; experimental
  patches are peeled off to reach the base but not committed. Use this only if
  you deliberately want to manage the core subset alone and keep experimental
  patches by hand.

During the reverse, any file segment that **won't invert** — because it was
deleted (`ccpu386\evidgen.h`) or overwritten by a later module overlay — is
automatically **frozen** (see below). bootstrap logs each one, so a built tree bootstraps without hand-holding;
you just get a short list of the files that can't be round-tripped through git.

## Frozen files (patched then deleted or clobbered)

Some files cannot be recovered from a fully-built tree: they were patched and
then **deleted** (`ccpu386\evidgen.h`, removed at the end of the main
`patch.cmd`) or **overwritten** by a later module overlay — one of the
`experimental/*/patch.cmd` xcopies shipping its own copy of a file an earlier
patch already edited. bootstrap detects these — absent files up front, clobbered
files when their reverse won't apply — marks them **frozen**, and:

* reverse/forward-applies only the *other* files in each affected patch, and
* at generate time lifts the frozen file's hunk **verbatim** from the original
  patch, so the regenerated `.patch` is unchanged.

The trade-off: a frozen file's hunk is not managed through git (its line numbers
can't be recomputed — the post-build content is gone). That's fine for generated/
deleted headers and module-overlaid build files. If you ever need to change such
a hunk, edit the saved original under `.patchsrc/.git/gitpatch/orig/<patch>` (or
the generated `.patch`) directly. `verify` covers every non-frozen file; frozen
hunks are correct by construction (copied verbatim).

If **every** file a patch touches is frozen, bootstrap records an *empty* commit
for it rather than treating the missing diff as an error — the commit still
carries the `Target:` trailer, so `generate` reproduces the patch from the saved
original.

> No patch set currently hits the overlay-clobber case. It used to:
> `experimental/haxm/minnt/v86` shipped its own `mvdm\v86\dirs`, which clobbered
> the hunk `haxm-ccpu.patch` had just applied and forced that file to be frozen —
> and because `mvdm\v86\dirs` was also the *only* file in the former
> `experimental/hyperv/minnt/build.patch`, that patch became the all-frozen case
> above. Both went away when `mvdm\v86\dirs` became `DIRS= $(V86MON)`, selected
> by `bld-minnt.cmd`, with a single producer. The handling stays for the next
> overlay that does this.

## Apply order

`generate` and `verify` use the canonical order (mirrors `patch.cmd`):

1. `patches/common/*.patch`
2. `patches/<repo>/*.patch`   (`repo` = `minnt`, override with `GP_REPO=old-src`)
3. `experimental/cvidc-new/` → `cvidc-new.patch`, then `cvidc-minnt.patch` (minnt)
4. `experimental/haxm/`      → `minnt/*.patch`, then `haxm-dpmi.patch` (minnt)
5. `experimental/hyperv/`    → `minnt/*.patch` (minnt)
6. `experimental/adlib/*.patch` (minnt)
7. `experimental/vesa/`      → `vesa.patch`, then `vesa-lfb.patch`
8. `experimental/vddmem/*.patch`

`hyperv` must stay after `haxm`: `hyperv/minnt/timer.patch` edits
`softpc.new\host\src\nt_timer.c`, which `haxm/minnt/haxm-ccpu.patch` has
already changed, so its line numbers only make sense on the post-haxm state.

`vesa` is listed by name rather than globbed, and that is deliberate: `vesa.patch`
introduces the banked V7/VBE support and `vesa-lfb.patch` adds the VBE 2.0 linear
frame buffer on top of it, so the order is load-bearing — and it is *not*
alphabetical. A glob sorts `vesa-lfb` before `vesa` (`-` is 0x2D, `.` is 0x2E)
and silently inverts the dependency; the symptom is hunks landing at the wrong
offsets in `v7_video.c` / `vga_prts.c` rather than a clean failure.
`vesa\patch.cmd` names the two explicitly for the same reason. Any further vesa
patch added later is picked up by a trailing glob, after those two.

`vddmem` runs last, matching `patch.cmd`. It applies to both repos — its
`patch.cmd` has no `REPO` branch — and ships `nt_vddcap.{c,h}` as new files
(see the prep table below and *New / "shipped-as-is" files*).

Inspect it any time:

```bash
bash src/gitpatch/gitpatch.sh order      # TARGET <tab> TAG <tab> NAME <tab> ABS
bash src/gitpatch/gitpatch.sh files      # every file referenced by the patches
```

---

## Prep steps (what `patch.cmd` does besides patching)

`patch.cmd` and the `experimental/*/patch.cmd` scripts also create directories,
copy headers between directories, rename and delete files and run two `sed`
fixups. Those are **prerequisites** for the patches that follow, and nothing in
the `.patch` files describes them. `stage` transcribes them:

| When | What |
|---|---|
| before `patches/common` | create `host\inc\x86\{prod,pig}`; copy `cvidc\{gdpvar,sas4gen,cpu_c,CpuInt_c,evid_c}.h` and `mips\prod\pigreg_c.h` into `prod`; copy `patches/common/fmstubs.c` into `obj.vdm`; copy `v86\monitor\x86\{vdpm,longpath}.c` into `host\src`; the "Fixing CVID" `sed` over `cvidc\s????0*.c` |
| after `patches/<repo>` | publish `ccpu386\{cpu4gen,ccpusas4}.h` and `cvidc\evidgen.h` into `prod`, mirror `prod` → `pig`, delete `ccpu386\{gdpvar,evidgen}.h` |
| before `cvidc-new` | create `base\cvidcnew` from `experimental/cvidc-new/src` **plus a copy of the already-patched `cvidc` headers** |
| between `cvidc-new.patch` and `cvidc-minnt.patch` | `\cvidc\` → `\cvidcnew\` in `obj.vdm\{sources,sources.inc}`; the `BASEDIR`/`386_STDCALL` `sed` on the minnt `sources` files |
| before `haxm` | xcopy `experimental/haxm/v86` into `mvdm\v86` |
| after `haxm` | rename `v86\haxm\i386` → `x86`, delete `x86\sources`, `haxm\makefile`, `haxm\sources`, overlay `experimental/haxm/minnt/v86` |
| before/after `hyperv` | xcopy `experimental/hyperv/v86` into `mvdm\v86` |
| before `adlib` | xcopy `experimental/adlib/host` into `softpc.new\host` |
| before `vesa` | xcopy `experimental/vesa/softpc.new` into `mvdm\softpc.new` |
| before `vddmem` | xcopy `experimental/vddmem/softpc.new` into `mvdm\softpc.new` (drops `host\{inc,src}\nt_vddcap.*` in before `vddmem.patch` wires them into `host\src\sources.inc`) |

**Keep these in sync** when a `patch.cmd` changes — they live in the
`stage_prep_*` functions at the top of the staging section in `gitpatch.sh`,
and `stage_pre` / `stage_post` / `stage_mid` dispatch them off the tag column
of `order()`.

Out of scope, deliberately: `minnt\prepare.cmd` and `minnt\patch.cmd` (steps
3–4 of `doc/minnt.txt`) — the minntfix overlay, the old-DPMI swap and the
SDK/tools patches. They need the SDK/old-src archives and are a one-off
repository preparation. `stage` checks the obvious markers and warns if they
have not been run.

```bash
# look at the staged tree yourself, without touching .patchsrc
bash src/gitpatch/gitpatch.sh stage --src "/m/bld/wk/minnt/base" --dest /tmp/built
```

---

## Diagnosing a failed replay

When `bootstrap` cannot apply a patch it now rolls the working tree back to the
last good commit and prints three things before exiting:

1. the patch tool's own output (`Hunk #3 FAILED at 412`, `can't find file to
   patch`, …);
2. the `.rej` files it wrote;
3. a **per-file dry run**, one line per file in the patch:

```
---- per-file dry run --------------------------------------------
  mvdm/softpc.new/base/cvidcnew/evid_c.h       ok
  mvdm/softpc.new/base/cvidcnew/ev_glue.c      FAILS  [ABSENT from the source tree]
      can't find file to patch at input line 3
```

`ABSENT` means no pristine tree of this flavour has that file. Either a
`patch.cmd` creates it outside the patches (→ use `--mode scratch`), or it
belongs to the other repo layout (`mvdm\dpmi\486\*.asm` is old-src only —
check `GP_REPO`).

A **UTF-8 BOM** on a `.patch` produces exactly this symptom for the patch's
*first* file only: line 1 reads `<BOM>--- NT4\private\…`, which matches no
`^--- ` rule, so both GNU patch and (before this change) gitpatch's parsers
skipped that whole file segment silently. gitpatch now strips a leading BOM in
every parser, `generate` always writes files back without one, and `selftest.sh`
fails if any `.patch` in the tree starts with one. If a module behaves as if a
patch never applied, check for a BOM first:

```bash
for f in $(bash src/gitpatch/gitpatch.sh order | cut -f4); do
  head -c 3 "$f" | od -An -tx1 | grep -q 'ef bb bf' && echo "BOM: $f"
done
```

---

## Command reference

| Command | What it does |
|---|---|
| `order` | Print the canonical apply order. |
| `files` | Print every file referenced by the in-scope patches. |
| `stage --src CLEAN --dest DIR [--eol crlf\|lf] [--force]` | Replay `patch.cmd` end to end (prep file surgery **and** patches) into a scratch copy of a clean tree. The result is what an autobuild would have. |
| `bootstrap --src DIR [--mode patched\|clean\|scratch] [--scope all\|core] [--eol crlf\|lf] [--force]` | Build `.patchsrc` from a source tree (default scope `all` = whole patch set). `--mode scratch` stages first, so a clean tree is enough. `--eol` forces a uniform EOL in every committed blob (else sniffed; falls back to `crlf`). |
| `generate [--dest DIR] [--check]` | Regenerate all `.patch` files from git (this **writes** them); `--check` additionally runs `verify` on the result. |
| `verify [--dest DIR]` | Apply the (regenerated) patches to base, assert result == git HEAD. |
| `newfiles --src DIR` | List committed files absent from a pristine tree (ship-as-is candidates). |
| `add-source --src DIR <relpath>…` | Bring not-yet-patched original file(s) into the repo and fold them into the base commit (clean tree required). |
| `reflow` | Re-order commits to match the canonical tier order (common → repo → experimental). Use after committing a new patch at HEAD whose `Repo:` trailer belongs to an earlier tier. |

Environment overrides: `GP_REPO` (minnt/old-src), `GP_GITREPO` (working repo
path), `GP_PATCHROOT` (the `ntvdmpatch` dir), `GP_PATCH`/`GP_DIFF` (tool paths;
on git-bash / msys / cygwin, `GP_PATCH` defaults to the bundled
`util/patch.exe` — the same binary the autobuild uses — falling back to
`patch` on PATH; a Windows GNU patch from PATH may silently strip CRs on
reverse-apply and corrupt the base tree),
`GP_EOL` (`native`/`lf`/`crlf`, default auto-sniffed from the file's git blob,
else `crlf`), `GP_STYLE` (`minus`/`index`,
default `minus`) — `GP_EOL`/`GP_STYLE` apply only to commits without a recorded
`Eol:`/`Style:` trailer — and `GP_SCOPE` (`core`/`all`) for the `order`/`files`
introspection commands.

---

## Caveats & notes

* **Correctness vs. byte-identity.** Correctness is guaranteed by `verify`
  (apply → reproduces HEAD). *Byte-identity* with the previous hand-made files
  is best-effort: it holds for content and hunks; two cosmetic things can
  differ — see below — and neither affects whether a patch applies.

* **Two header styles.** Most patches use `--- NT4\private\…` / `+++ nt\private\…`
  (backslashes); `cvidcheap`, `ntvdmctl` and `sasgfx` use the SVN `Index: …` +
  `===` style. Both are parsed on input and faithfully reproduced on output
  (recorded per-commit as `Style:`). Override new patches with `GP_STYLE`.

* **Line endings.** The repo's patches are mixed LF/CRLF (the NT source is CRLF).
  `bootstrap` picks one EOL for the whole `.patchsrc` and normalises every
  file to it *at check-in* — both the base commit and every forward-applied
  patch commit — so `git show` / `git log -p` / `git diff` between any two
  commits read as targeted hunks rather than whole-file rewrites. The EOL is
  picked in this order:

  1. `--eol crlf|lf` on the `bootstrap` command line (or `GP_EOL=…`).
  2. Sniffed from a sample of the copied pristine files (majority wins;
     binary files are skipped).
  3. Default `crlf` (the NT source convention).

  `add-source` uses the same tree EOL for the file it imports; `generate`
  still reproduces each patch's recorded `Eol:` trailer (or, for a brand-new
  patch, sniffs the file's blob), so the emitted `.patch` matches the target
  convention regardless of what the git blob uses internally. When applying
  patches, structural header lines are always CR-stripped (GNU patch needs
  that) and content lines are normalised to the tree's EOL so they byte-match
  the target file. Keep `core.autocrlf=false` in `.patchsrc` (bootstrap sets
  it) so nothing sneaks around this.

* **Multi-file patch ordering.** Within a patch, files are emitted in the order
  recorded by the `Files:` trailer (captured from the original at bootstrap).
  New multi-file patchsets you author later are emitted in git's name order; if
  you need a specific order, set the `Files:` trailer on the commit.

* **Multi-segment files consolidated.** A couple of patches list the *same* file
  in two separate `--- ` segments (e.g. `wow32.patch` for `wudlg.h`,
  `minnt/cvidc.patch` for `cvidc\sources`). git captures all of a file's changes
  in one diff, so regeneration emits a single consolidated segment. The result is
  equivalent and applies to the same end state (verify confirms it), but those
  one or two `.patch` files will differ from the originals after the first
  `generate` — a one-time, intentional cleanup.

* **Experimental module pre/post steps.** The module `patch.cmd`s also `xcopy`
  new files and (haxm) rename `i386`→`x86` *after* patching. Those affect the
  *build*, not patch generation, and `--mode patched` already starts from the
  post-everything tree, so generation is unaffected. If you ever change a module
  to patch a file under a renamed path, just re-run `generate --check`; verify
  will tell you immediately if something doesn't round-trip.

* **Scope.** gitpatch manages the NTVDM source patch sets above. The build-
  environment patches (`minnt/sdk.patch`, `tools.patch`, `be.patch`,
  `wow16-xp.patch`) are applied with `-p0` to non-NTVDM trees and are out of
  scope; keep maintaining those by hand.

---

## Self-test

`selftest.sh` builds a synthetic source tree + two chained patches (the second
depends on the first and also creates a new file) and exercises the whole cycle
— clean bootstrap, reverse-apply bootstrap, generate, verify, CRLF preservation,
and newfiles detection. It also builds a synthetic `experimental/cvidc-new`
module to cover `stage` / `--mode scratch` and UTF-8-BOM tolerance, and checks
the real patch root for the hyperv tier and for BOM'd `.patch` files. Run it
anywhere to sanity-check the engine:

```bash
bash src/gitpatch/selftest.sh
```
