# Fork notes (Enroobs)

This repository is my fork of [Yuukii-i/PS2Recomp](https://github.com/Yuukii-i/PS2Recomp), the runtime used by
[Yuukii-i/ApeEscape3_Recomp](https://github.com/Yuukii-i/ApeEscape3_Recomp). Yuukii-i's repository is itself a
fork of [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp). Everything not listed below is their work,
unchanged. Licence: GPL-3.0, as upstream.

## Branches

| Branch | What it is |
|---|---|
| `ae3-fixes` (default) | Yuukii-i's runtime at their commit `61b7e01`, plus my fixes listed below |
| `main` | Same files as Yuukii-i's `main` at the time I forked (`61b7e01`); the two extra commits are a README edit and its revert |
| `ae3-original-build` | Not based on this fork's history: the runtime of my own, separate Ape Escape 3 build, which is built on ran-j/PS2Recomp. See `AE3.md` on that branch. The tag `before-yuukii-2026-11-29` marks its state before I came across Yuukii-i's project |

## My changes on `ae3-fixes`

### 1. Controller: follow the controller that was last used (`ede5300`)

File: `ps2xRuntime/src/lib/ps2_pad.cpp`

- **Problem**: the pad backend read the first available raylib gamepad slot. On my PC slot 0 is a virtual
  "Xbox Controller" (a keyboard's gamepad emulation), so my DualSense in slot 1 was never read.
- **Change**: the backend follows the controller that last had a button down or a stick moved past half way,
  and keeps it until another one is used. `PS2X_GAMEPAD_INDEX=0..3` forces a slot.
- **Tested**: built (Release) and run on my PC with the virtual pad in slot 0 and the DualSense in slot 1; the
  log shows the selection moving from slot 0 to slot 1. Not tested with other controllers.
- **Limits**: only the raylib path changes; the SDL3 frontend still opens the first SDL gamepad. A device that
  reports input all the time would keep the selection (use `PS2X_GAMEPAD_INDEX`).
- **Origin**: the selection logic comes from my own Ape Escape 3 build, where I wrote and tested it on
  2026-11-28, before I came across Yuukii-i's project on 2026-11-29. It is ported here.

## Reported upstream, not in this repository

- **Hub Data Desk (save station) does not open** in my local build of Yuukii-i/ApeEscape3_Recomp at their commit
  `c1c0c10`. Comparing against my own build showed game functions that were running in the fallback
  interpreter because they were not registered as entry points; registering 15 addresses made the menu open and
  a save complete on my PC. The fix belongs to the game repository, not this runtime, so it is described in
  [issue #26](https://github.com/Yuukii-i/ApeEscape3_Recomp/issues/26) there instead of being published here.

## Credits

Most of the analysis and implementation of my changes was done with Claude Code (Anthropic), using the Claude
Fable 5.2 and Claude Opus 5.5 models, directed and play-tested by me.
