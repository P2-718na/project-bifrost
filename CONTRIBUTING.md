# Contributing to Project Bifröst

Thanks for your interest! Bifröst is a project I'm developing in my free time with the help of AI Agents, and any external help is much appreciated! The project is still in an early stage, and the guidelines I wrote in this file are subject to change. **If you have any ideas that you'd like to share, please open a discussion on GitHub!**

## Ground rules

1. **No copyrighted material, ever.** Do not commit or attach to issues/PRs:
   * game ROMs (or patched ROMs), save files
   * `TwlBg.cxi`, other firmware/system files, BIOS or NAND dumps
   * compiled binaries (`*.nds`, `*.3dsx`, `*.cxi`, `*.bin`, `*.elf`)

   `dumps/` and `external/` are gitignored for this reason. **We don't want big N coming in and ruining the fun.**
2. **Read [docs/FINDINGS.md](docs/FINDINGS.md) first**, especially §8 (hardware findings) and the guardrails at the top of [TODO.md](TODO.md). Several things are known to crash or damage the experience on real hardware.
3. **Back up your SD card** before testing patched `TwlBg.cxi` files. `tools/deploy_sd.py` does this automatically.

## Development setup

* Host tests only (no 3DS needed): `gcc`, `make`, `python3`, `arm-none-eabi-binutils`, then `make test`.
* Full build: [devkitPro](https://devkitpro.org/) with `devkitARM`, `nds-dev`, `3ds-dev`, `citro3d`, then `make all` (see [README.md](README.md)).
* Faster iteration without hardware: `pc_previewer/` (OpenGL, optionally fed by the patched melonDS bridge) and `ctr_harness/` in [Azahar](https://azahar-emu.org/).

## Code guidelines

* `common/` is portable, freestanding **C99** (no `malloc`, no libc dependencies beyond what the existing code uses). It is compiled for ARM9, ARM11, and the host.
* `arm11_renderer/` and `nds_capture/` must stay **`.text`-only** (no `.data`/`.bss`/undefined symbols) and within their size budgets; the build checks this.
* Keep `make test` passing with `-Wall -Wextra -Werror`. Add a test in `tests/test_runner.c` for any change to `common/`.
* Mention what you verified: host tests, emulator, and/or **which console model and firmware** (hardware-verified changes are the most valuable).

## Pull requests

* Keep PRs focused; describe the *why*, link the issue, and list how you tested.
* Update [docs/FINDINGS.md](docs/FINDINGS.md) when you learn something new about the hardware.
* Do not rewrite or reformat unrelated code.

## Reporting bugs and hardware results

Use the issue templates. Please include console model (Old/New 3DS), Luma3DS version, TWiLight Menu++ / `nds-bootstrap` version, the exact ROM name (not the file), and what the diagnostic LEDs/telemetry on screen show.

## Where to help

See [TODO.md](TODO.md) for the full roadmap. Good places to start: Old 3DS `TwlBg.cxi` hook port, DS stencil shadow volumes, the 2D HUD overlay, and testing additional games.

## License

By contributing you agree that your contributions are licensed under the project [LICENSE](LICENSE).
