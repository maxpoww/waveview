# waveview

The Hyprland plugin of [StandardOS](https://github.com/maxpoww/StandardOS):
the **overview** (every desk of every screen in one grid, live), the
**stage**, and the **title bars** of its windows.

One shared library, built from two parts: a C++ shim that lives inside the
compositor (`src/main.cpp`, `src/hyprbars/`) and a Rust brain that decides
where things go (`rust/`).

## Building

The plugin reads Hyprland's internals, so it must be compiled against the
exact Hyprland it is loaded into: Standard's, with Standard's patches. The
system's flake does that (`flake.nix` in StandardOS builds this repository as
its `waveview` package, against the same overlay as the compositor). It is
not a plugin for a stock Hyprland.

On the development machine: `nix-build` here, with `~/Golem` beside it.

## License

**GPL-3.0-or-later.** Copyright © 2026 Max Power. See [LICENSE](LICENSE).
The same license as StandardOS.

The title bars (`src/hyprbars/`) are a fork of hyprbars from
`hyprwm/hyprland-plugins` and keep its BSD-3-Clause license:
`src/hyprbars/LICENSE.hyprbars`, with where the code came from and what was
changed in `src/hyprbars/PROVENANCE.md`.

A security problem is reported in private: see [SECURITY.md](SECURITY.md).
