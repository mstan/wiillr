# wiillr

Shared Wii runtime, host-native HLE services and static recompilation tools.

The player executes compiled PowerPC code when its live identity matches and
uses a linked, counted interpreter for misses. A miss does not stop the game.
HLE IOS, DSP and graphics are host service implementations; AOT CPU execution
still implements guest instruction semantics. Development listeners and cost
rings are off in player builds; ordinary players link the no-control interface
instead of the listener implementation. Enable `WIILLR_DEVELOPMENT` for development;
the separately named `wiillr-native-qa` target retains stop-on-miss coverage QA.
Only `WIILLR_DEVELOPMENT=ON` compiles and links TCP controls. Selecting review
packaging alone does not enable them. Owner reviews that need TCP controls use
optimized development builds and are never publishable; a nonzero control port
is still required. Release packaging rejects development builds and
listener-bearing executables. Review packaging rejects legacy TCP review
binaries that were not compiled as development builds.

Developers building titles with LZ11-compressed programs need stable Rust
and Cargo. Initialize submodules recursively to get the pinned
[compression core](https://github.com/RetroPortingToolKit/recomp-compression-core).
The generator and native runtime use the same source revision. For MinGW
builds install the Rust x86_64-pc-windows-gnu target. Universal macOS
builds need both x86_64-apple-darwin and aarch64-apple-darwin targets.
The compiled decoder ships with the game.

Wii disc images (plain ISO, CISO, GCZ, WIA, RVZ, WBFS) are read through the
pinned [image core](https://github.com/RetroPortingToolKit/recomp-image-core),
which is built from the same submodule tree.

Application identity, original-code bindings, game-specific presentation and
release configuration belong to pinned consumers:

- [Wii Menu Recomp](https://github.com/mstan/wii-menu-recomp)
- [Mega Man 9 Recomp](https://github.com/mstan/MegaMan9Recomp)

The engine supplies disc/WAD/NAND handling, native saves, input, diagnostics,
session/window controls, guarded memory/code operations and shared NW4R codecs.
Consumers supply product, native-hook and launcher policies through the CMake
interfaces. Original on-disk inputs remain read-only. Valid guarded in-memory
image/RAM writes, overlays and hooks remain supported.

Use [developer tools](docs/developer-tools.md) for inspection and preparation.
See [building](docs/building.md) and [native runtime](docs/native-runtime.md)
for supported source routes and service contracts. All builds default to HLE;
missing required HLE sources are reported explicitly.

Build metadata records actual source roots and exact revisions, including
verified offline providers; the selected graph is not inferred from gitlinks.
No firmware, keys, NAND, generated guest code or user saves are committed.

The runtime and build tools use [GPLv3 or later](LICENSE). Imported components
retain their terms; see [licensing](LICENSING.md). The independent Menu annotation
utility lives in its consumer and retains its separate license.
