# Changelog

All notable changes to dcrecomp. Format: [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
versions: [SemVer](https://semver.org/). No release has been tagged yet.

## [Unreleased]

### Changed
- Relicensed MIT -> GPL-2.0. The HAL's PVR2/Holly/AICA handling and the Maple
  DMA handler are derived from Flycast (GPL-2.0), so MIT was never accurate.
  `NOTICE` lists what is derived.
- Default branch renamed `master` -> `main`.
- Per-title entry points moved out of `static_recompile.py` into a game-repo
  `--entries` file; `sh4_disasm.py` now uses the recompiler's function
  discovery (#2, raised in #1).

### Added
- `static_recompile.py --mid-entries FILE`: addresses made enterable through
  the dispatcher without becoming function boundaries (e.g. every call return
  point, for games that resume coroutines by return address).
- `static_recompile.py --volatile-literals FILE`: literal-pool words the game
  rewrites at run time are loaded from memory instead of baked in.
  `DCRECOMP_LITWATCH=<file>` finds them.
- `DCRECOMP_GDTRACE=1` logs every GD-ROM syscall and read.
- `sh4_irq_reset_nesting()`, `sh4_set_dmac_reg()`, and an optional weak
  `sh4_native_stack_hook()` used by `sh4_dump_native_stack()` off Windows.

### Fixed
- `static_recompile.py` dropped calls and jumps around delay slots: a call
  whose slot is also an entry point, and a call or jump (incl. `rte`) whose
  slot is the first word of the next function, never called/jumped.
- `static_recompile.py`: `bsr` did not set PR; `ldc`/`stc` of SSR, SPC, SGR,
  DBR (and `.l` forms) were silently dropped; `rte` fell through instead of
  jumping to SPC.
- GD-ROM BIOS: TOC entry for track 3 (Katana gdFs mount failed with -51),
  bytes transferred in `GetCmdStat`, interrupt acknowledge in syscall 5,
  `GET_VERS` (command 40).
- CH2-DMA completion now also sets DMATCR2 = 0 and CHCR2.TE.
- TA: a bare End Of List closes the next list in Kamui's order instead of the
  last list that had polygons.
- Linux headless build: missing `time.h`/`unistd.h`, and
  `sh4_install_crash_handler()` was Windows-only.
- `static_recompile.py` crashed writing `dispatch_table.c` to an output
  directory that did not exist yet (#2).
- Builds without OpenGL/GLEW failed to link: `pvr2_screenshot` had no headless
  stub (#4).

### Removed
- `docs/flycast-extraction.md`: described a vendored `flycast/` tree that was
  removed in August. The plan is in `ROADMAP.md`.
