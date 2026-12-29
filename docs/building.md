# Building Wii titles

Initialize a title's submodules recursively. Its `product.json` supplies the
supported original image, hooks, artwork and package metadata. Build and package
through the engine; a title has no separate build pipeline.

From a title checkout:

```sh
python wiillr/tools/title.py --title product.json build --source /path/to/original-input --build-dir /path/to/build --cache-dir /path/to/shared-cache --jobs 2
```

For a disc title, use the supported original Wii disc image as `--source`.
Supply your console's 16-byte common key as `--common-key /path/to/key.bin`
when reading an encrypted partition. Keep both inputs outside the source tree.
The product declares `Import` as `disc` and sets `WIILLR_DISC_REMOTES` to the
number of local Wii Remotes before including the engine's
`cmake/DiscProduct.cmake`. The builder checks the disc ID, disc number,
revision, IOS, title identity and main DOL digest before generating the
catalog. This path supports a single main executable. Titles loading other
programs also need their runtime program definitions.

For a disc with a channel partition identity (00010004), declare the exact
16-digit lowercase title ID in original.disc.partition_title_id and use
the corresponding package Boot path. This identity can differ from the
disc ID. The importer verifies both against the selected image.

A disc with dynamically linked REL v3 programs declares `original.disc.rel`
in `product.json`. Set `count` to the number of distinct module IDs and
`inputs` to an ordered list of objects with `path` (exact disc filesystem
path) and `sha256` (digest of the original file). List each loose REL and
each RARC containing RELs once. The build verifies the inputs, decodes
Yaz0 through recomp-compression-core and generates native functions for
the single executable section in each module. In the product CMake file,
set `WIILLR_DISC_REL_LINK` and `WIILLR_DISC_REL_UNLINK` to the verified SDK
function entries that return the link and unlink results. If two wrappers
tail-call a common link implementation, bind the returning implementation.
If the executable permanently retains its modules and omits OSUnlink,
set WIILLR_DISC_REL_RESIDENT instead of declaring an unlink site.
This uses the same guarded
PowerPC emitter as the main program. The game's loader still chooses the
live addresses and links the imports. Save states retain the active
locations in catalog order and validate them against the restored code.

For an unpackaged development build, add `--no-package --cmake-definition
WIILLR_DEVELOPMENT=ON`. The resulting `bin/game.ini` describes the title.
Use the matching runtime libraries from the build products. On first launch,
choose the key in Settings and the original game disc in the launcher.
The launcher remembers the file paths in the local profile. The original
image remains read-only and native saves use the profile's writable NAND.

A channel uses its original WAD as `--source` and also needs
`--system-backup /path/to/nand.bin`, an original BootMii backup. A system title
uses its supported original NAND backup or extracted NAND directory. The
builder reads the original files, validates their content identities and
generates PowerPC code in the build directory. Source dependencies are fetched
at immutable public revisions. No private engine checkout or frozen catalog
download is required.

Use Python 3.10+ with the `cryptography` package used by the WAD importer,
Git, CMake 3.25+, Ninja and a C++23 compiler. Windows uses
MinGW-w64 for the application and graphics service; `MINGW_PREFIX`, `CC` and
`CXX` can select an installation. SDL3 and the pinned graphics/DSP dependencies
must be available to CMake. Preserve existing build trees for incremental work.
Use the same `--cache-dir` for titles on the same engine to reuse graphics
sources, objects and compiler results. Fresh build trees use installed ccache
only when `CCACHE_DIR` is set during configure. This covers generated PowerPC C,
engine C++ and the recompiler tool. Existing trees retain their game and engine
compiler commands, so adopting caching does not invalidate the catalogue. In a
tree first configured with the recompiler's own `DOLRECOMP_USE_CCACHE` caching,
the recompiler tool's objects rebuild once without it. To enable caching in an old
uncached tree, set the standard CMake compiler launchers when a full recompile
is already necessary.
The canonical build entry sets `CCACHE_DIR` to `compiler` under `--cache-dir`
unless it is already set. The folder chosen at a tree's first configure is
fixed into its compile commands; a later direct Ninja invocation keeps using
that folder even without the environment variable. A plain configure without
`CCACHE_DIR` does not enable caching. Explicit CMake compiler launchers, including
an empty launcher to disable caching for that language, are preserved. The Wii
build disables the recompiler's separate `DOLRECOMP_USE_CCACHE` auto-selection;
it inherits the shared launcher instead. Without ccache the ordinary
compiler still works. Changing compiler options or an ABI still requires new
objects; ordinary edits use the retained build tree incrementally. Do not
delete a build tree or switch compiler launchers merely to refresh a package.

`--version` selects the package label, `--output-dir` selects archive output,
and `--no-package` stops after compiling and staging. `--inputs-dir` remains
available for a previously generated, verified source-input bundle. It cannot
be combined with `--source`. `--check` validates prerequisites and supplied
inputs; generating new inputs through `--source` may compile preparation tools.

Release builds are optimized and use the native path with a counted CPU
interpreter fallback. Development listeners and diagnostic histories are off.
Generated source, game files, firmware, keys and native saves never belong in
Git or release archives. Players select their own original files in the shared
launcher; no compiler is shipped with the player application.

For catalog-free engine tools, use `python tools/build.py` from the engine
checkout. See [developer-tools.md](developer-tools.md) for their command line.
