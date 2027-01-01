# wiillr developer tools

The developer bundle inspects original Wii inputs, runs bounded discovery and
prepares content-verified PowerPC compilations. It is separate from the Wii Menu
player application. It contains no game content, firmware, console
keys, prepared NAND, saved progress or generated guest catalog.

![wiillr inspecting supplied NAND metadata](images/wiillr-tools.png)

Use host Python 3.10 or newer. Add the bundle's `bin` directory to PATH, or run
`bin/wiillr` on Linux/macOS and `bin\wiillr.cmd` on Windows. The launchers select
`python3` or the Windows Python launcher; `WIILLR_PYTHON` can name another Python
executable. From a source checkout, use `python tools/wiillr.py` instead.

```text
wiillr --help
wiillr --version
wiillr inputs --help
wiillr discover --help
wiillr prepare --help
wiillr install-wad --help
wiillr install-ios --help
```

Arguments after the command go directly to the existing Python tool. Its output,
validation and exit status are preserved. Run a command's help for its complete
options. Paths containing spaces must be quoted by the calling shell.

## Inspect and discover

Inspection reads metadata without changing the input. Content hashes and title
identity checks do not establish signature verification or game compatibility.

```text
wiillr inputs wad "original game.wad"
wiillr inputs nand "original extracted NAND"
wiillr discover --nand "original extracted NAND" --nand-profile "owned NAND copy" --title 0000000100000002 --work-root "new discovery" --steps 10000000
```

`discover` uses bundled `wiillr-discover` by default. `--processor starlet`
selects `wiillr-starlet-discover`. An explicit `--executable` always takes
precedence. `--ppc-mode static` and `mixed-discovery` require a separately built
catalog-equipped executable; the tool-only bundle does not contain one.
Native IOS37/80 selection requires its explicit existing command option and a
matching rebuild; the default developer executable has no native IOS provider.
The example uses the IOS4 Startup Menu development target. Retail Menu/IOS80
and Mega Man 9/IOS37 need the matching provider and `--native-ios80` or
`--native-ios37` respectively. Original-IOS execution remains a separate
build-selected route.

Discovery uses a new work directory and an isolated writable NAND copy. Supply
the DSP ROM/coefficient pair if the selected executable requires them. Automated
runs default to no host audio; `--interactive` selects the existing visible,
audible development route. Discovery interpretation and counted native misses
are development evidence, not accepted native execution.

The original-IOS inspector and `wiillr-nand-setup` can also be invoked directly
from `bin` when included in the build. Their usage describes the required
original inputs. Installing or inspecting data does not prove original title
startup, and these tools do not synthesize missing hardware or firmware state.

## Prepare a static catalog

### Experimental disc inputs

Wii disc images are read by the pinned
[recomp-image-core](https://github.com/RetroPortingToolKit/recomp-image-core):
plain ISO, Wii CISO, GCZ, WIA, RVZ and WBFS (split `.wbf1` parts are joined),
chosen by content. Original images stay read-only. WIA and RVZ carry their
partitions' title keys and need no console key. The other containers need the
player's own 16-byte Wii common-key file to decrypt the game partition; without
it the tools report that keys are required. Keys are passed at run time only and
are never printed, logged or written. The core checks the first cluster's H0
hashes to reject a wrong key; ticket signatures and H1-H3 are not authenticated.
A scrubbed WBFS or CISO omits unused blocks, which read as zero.

`wiillr-disc-image describe IMAGE` reports the container and partition table
without a key. `wiillr-disc-image inspect IMAGE [COMMON-KEY] [--extract NEW-PRIVATE-DIRECTORY]`
lists the game partition's files and executables and can extract the DOL inputs
with `inspection.json`. `wiillr-disc-image hash IMAGE [COMMON-KEY]` prints the
SHA-1 of the decrypted game partition, which matches across containers of one
disc.

The direct discovery executable accepts `--disc IMAGE [COMMON-KEY]` after
its other options. A plain ISO is mounted in place; any other container is
expanded once into `disc-cache` under `WIILLR_USER_DIR` (else the per-user
local data folder) and reused while the source file is unchanged. `--ios-profile 35` selects the native IOS35 v3608 development
memory contract. This DOL-entry route reserves the original FST from MEM1 arena
allocation, exposes the disc capacity/partition metadata and mounts the real
image. Original apploader execution and authenticated partition changes are
not implemented. It does not extend the NAND-oriented `wiillr discover` wrapper.

The native DI provider implements partition data reads for this explicit route,
plus restricted raw reads and the retail drive's ReportKey error. Raw commands
retain the shared drive's asynchronous completion. Encrypted partition reads
are a synchronous development implementation; their timing remains unqualified.
Busy drive requests wait without losing the earlier reply. Missing services
still stop discovery; this route does not establish native title acceptance.

Consumers may select `WIILLR_REMOTE_EXTENSION=nunchuk` for the development
default. Each Remote input carries its own extension state. Left stick and
shoulder inputs feed Nunchuk movement/C/Z independently of Remote D-pad/Sync.
The loopback interface accepts `remote INDEX BUTTONS [X Y POINTING PRESENT PAIRING]`
and `nunchuk INDEX X Y BUTTONS [ACCEL_X ACCEL_Y ACCEL_Z]`. Indices are 0–3;
button masks are hexadecimal and other values decimal. These test commands
select scripted ownership and use ordinary Bluetooth/HID traffic, never guest
gameplay flags. Nunchuk registers, encrypted reads and report modes 0x32/0x34–0x37
are supported; MotionPlus and other extension types remain unsupported.

### Verified code preparation

A source build for Wii Menu 4.3U also prepares the setup library linked by
the Menu. Keep the matching Menu resources and shared content in the original
system backup. The build resolves the shared library by its title metadata,
decodes it, and applies its code relocations against the original export
table. Only complete text pages enter the catalog. The running Menu still
loads and links the library itself, and every native dispatch still requires
a matching page. No recorded setup session is needed to build it.


For Wii Menu 4.3U reverse engineering, the [source and annotation guide](https://github.com/mstan/wiillr/blob/wiillr-v0.1.1/docs/wii-menu-references.md)
describes the version-verified symbol index and addressed disassembly. Its
`tools/annotate_wii_menu.py` helper in the Wii Menu consumer runs from its source checkout; it does not
change catalog coverage or the prepared executable.

`prepare` uses bundled `dolrecomp` unless `--compiler` supplies another path.
It validates the retained DOL, discovery receipts, journals and code-page hashes,
then invokes the bundled overlay generator with preserved Broadway execution
namespaces. Its preparation receipt is not a runtime acceptance result.

```text
wiillr prepare --capture "verified discovery" --work-root "new prepared catalog"
wiillr prepare --dol "original.dol" --work-root "new DOL catalog"
wiillr prepare --catalog "verified prepared catalog" --work-root "new combined catalog"
wiillr prepare --catalog "base catalog" --disc-trace game.log misses.jsonl pages --work-root "extended catalog"
```

For dynamically loaded disc code, start the original disc in a counted native
build with `GCN_INTERP_JOURNAL` set to a fresh journal file and
`GCN_INTERP_BLOB_DIR` set to a fresh directory. Exit normally after reaching
the relevant scene. Supply that session's log, journal and directory together
with the exact base catalog used for the run. Preparation checks the base
receipt, session counters, captured pages and faulting instructions. Repeat
`--disc-trace` for additional sessions. To replace stale variants after a
layout change, use the original `--catalog` and pass the extended catalog
that produced the new trace as `--trace-catalog`. It must contain every
original page. Keep all captures private.

For an incremental developer build, use the same verified inputs and pass
`--cmake-definition WIILLR_PPC_GENERATED_DIR=<extended-catalog>/generated`
to `tools/title.py` during the build. Use absolute paths. The original catalog
stays intact. The player runs compiled code and never needs these build inputs.

Repeat `--capture`, `--dol` or `--catalog` as needed. A boot DOL alone does not
cover later loaded or relocated code. Keep the original inputs and verified
captures needed to reproduce those variants. Configure the native build with
`WIILLR_PPC_GENERATED_DIR` pointing to the resulting `generated` directory;
native qualification still requires zero interpreter execution and native misses.

## Install supplied content

These commands operate only on a stopped, marked, owned NAND copy. Preserve the
source inputs and keep native saves and licenses when updating an existing copy.
Use a new receipt path; existing receipts are not overwritten.

```text
wiillr install-wad --wad "original game.wad" --common-key "private common-key.bin" --profile "owned NAND copy" --receipt "new WAD receipt.json"
wiillr install-ios --source "original extracted NAND" --title 0000000100000025 --profile "owned NAND copy" --receipt "new IOS receipt.json"
```

WAD preparation uses the existing optional `cryptography` dependency, including
when showing that tool's help. Install the supplied requirements into your
chosen Python environment when using it:

```text
python -m pip install -r lib/wiillr/tools/requirements-inputs.txt
```

The offline `--offline-key-index 0` option, where needed, is explicit and recorded
separately from the original ticket. It does not rewrite the ticket's key index
or establish signature verification. The player package's native game/DLC import
is a separate user-facing path.

For a running development executable, the bundled `wii_control.py` provides the
existing loopback control protocol. Its text commands need only Python; PNG frame
export additionally uses Pillow. Use only the port of the process you own.

## Build and stage the bundle

Native CMake targets are `wiillr-discover`, `wiillr-starlet-discover` and
`wiillr-nand-setup`; `dolrecomp` comes from the shared PowerPC compiler build.
The developer bundle does not require `WIILLR_PPC_GENERATED_DIR` or a game
catalog. Native tools are staged when their executables exist in the supplied
build directory. Missing executables require an explicit path or a later build;
Python inspection remains available.

```text
python tools/developer_bundle.py --repo . --build-dir build --stage "new developer stage" --version 0.1.0
```

The Python API is
`stage_developer_bundle(repo: Path, build_dir: Path, stage: Path, version: str) -> list[Path]`.
It accepts a new or empty destination and never merges over an existing bundle.
It searches only `bin`, the build root, `Release` and `RelWithDebInfo` for the four
named native tools. Python sources live in `lib/wiillr/tools`, with the shared
overlay generator at its original relative path and the applicable source
licenses beside the payload. A `build-products.json` input-provider location
resolves the generator and license from `inputs_dir/deps/gc-wii-core`, so source
snapshots do not need a recursive submodule checkout. Without that metadata, staging uses
the checkout's `external/gc-wii-core`. Only those explicit provider source files
are read; the private catalog and genuine inputs are excluded.
The release packager adds each platform's native
runtime dependency closure and final notices before producing an archive.
`tools/collect_licenses.py` also reads each staged Windows PE for runtime code
linked into it: the MinGW-w64 CRT (every MinGW-built program or DLL), libgcc
(GCC-compiled), and statically linked libstdc++ or winpthreads. Each adds its
notice from `LICENSES/third-party/SOURCES.json`. A GNU-linked PE without a
recognised MinGW-w64 runtime, or a missing or changed notice text, stops
packaging before any notice is staged.
Third-party code compiled into the project's own Windows programs (the native
program, the native graphics module and the developer tools) has a second,
fail-closed gate driven by `LICENSES/third-party/static-code.json`. A library
family is present when one of its patterns matches a defined COFF symbol that
is not an import thunk, or the image bytes outside the import name and symbol
tables. Each present family needs a reviewed component whose version evidence
and source pins hold; the component names its notices, which are byte-exact
upstream texts pinned by SHA-256, commit and blob in `SOURCES.json` (stb,
tinyfiledialogs, FreeType, Abseil, Aurora, magic_enum, xxHash, Dawn) or the
project's own source notices with a pinned upstream text (Dear ImGui, fmt,
mbedTLS, tiny-AES-c). Packaging refuses, naming the program and family, when a
family has no reviewed component (a new library or version, including the
known-library markers listed without a component), a source pin moved, a
notice is missing or differs, or a component expected for the native or
graphics program is no longer detected (a stale catalogue or a stripped
symbol table) and carries no `optional` reason. When a new library is linked,
add its upstream licence under `LICENSES/third-party/`, record it in
`SOURCES.json`, and add a component with evidence, source pins and roles.
Not being able to look also refuses: a PE the scan cannot read, a project
program without a COFF symbol table, an empty catalogue section, or a program
role whose file is not staged. Staged prebuilt and packaged DLLs are scanned by
markers under the same rule: a family found in one needs a component with the
`bundled` role bound to that file name, and a DLL listed under `prebuilt` must
match a catalogued SHA-256 (the release it came from is recorded) and show
every listed component, so the Dawn DLL needs its Abseil, SPIRV-Tools and
SPIRV-Headers texts and SDL3.dll its hidapi texts. Linux (ELF) and macOS
(Mach-O) binaries are outside this gate.
Release packaging requires all four native tools; the staging helper also
supports a source-only bundle while builds are being prepared.

Keep keys, firmware, NAND, game content, captures, native saves and generated guest
code outside source control, including private repositories. Preserve build
identities and validate the resulting binaries separately on each release platform.
