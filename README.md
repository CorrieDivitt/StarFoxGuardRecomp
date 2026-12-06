# StarFoxGuardRecomp

Work towards a static recompilation of Star Fox Guard (Wii U) as a native Windows program, with PCVR, Meta Quest 3 and Steam Frame builds planned.

**Status: early. The game's program translates to C; nothing has been built or run yet. This is not a playable game.**

## No game data

This repository contains tools and original runtime code only. It contains no game files, no translated game code, no keys and no built programs, and it never will. You need your own copy of Star Fox Guard (USA, `WUP-P-BWFE`, title `00050000101BEC00`, version 0), extracted to `code`, `content` and `meta` folders.

## How it works

The tools fetch a pinned commit of [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp) (recompiler, native Cafe OS libraries, GX2 on Vulkan), adapt it for a different game with the patch scripts in `tools/runtime_patches`, translate `PRJ_031.rpx` to C and build both together. The approach and most of the tools come from [CaptainToadRecomp](https://github.com/rhemfur/CaptainToadRecomp).

```powershell
# PowerShell: fetch the pinned reference into .\upstream and extend it
.\tools\setup_reference.ps1
```

```powershell
# PowerShell: check the game's imports, then translate it (game = your extracted folder)
python tools\audit_rpx.py --game <game> --upstream upstream --output local-reports\audit.json
python tools\recompile.py --game <game>
```

## Licence

MPL-2.0, see `LICENSE` and `THIRD_PARTY_NOTICES.md`.

Not affiliated with or endorsed by Nintendo or PlatinumGames. Star Fox is a trademark of Nintendo.
