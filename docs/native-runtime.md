# wiillr native runtime reference

The Wii Menu package has its own startup launcher. Open `Wii Menu.exe`, choose
**Import NAND backup** or **Import extracted folder**, and provide your own
system data. This release supports Wii Menu 4.3U with its native IOS80 provider.
Other Menu revisions are identified and rejected before launch. A BootMii
backup uses its embedded keys when available; the optional Console keys control
accepts its matching `keys.bin` or 128-byte OTP backup. Extracted NAND folders do
not need a separate key file.

Setup verifies the supported Menu content, installed metadata, UID and system
settings before enabling launch. It creates a new writable managed copy and
preserves the source backup, native saves and settings. Importing another system
creates another managed profile and selects it only after validation succeeds;
it never merges over existing progress. Original IOS80 firmware is optional for
this native provider. This does not qualify original-IOS title startup.

The startup screen provides four independent Wii Remote assignments and a
**Wii Peripherals** section with USB 1, USB 2 and SD Card. USB ports accept the
host keyboard or raw mass-storage images; the SD slot accepts a raw SD image.
USB 1 defaults to Keyboard, and the other slots start disconnected. Images must
already exist and contain the desired filesystem; the launcher does not format
them. New image selections default to read only. Clear Read only to allow guest
writes, and use Eject to flush and detach an image. Selections persist in the
same preferences directory as the launcher settings.

Every launcher's Mods tab lists the engine catalog first, then the title's own
features. The catalog uses recomp-mod-core under `<user dir>/mods`: `.rmod`
package import, persisted selections (`state.toml`) and plugin activation.
The engine's **Widescreen** package is on by default with Fit to screen. It
sets the console's own display aspect (SYSCONF `IPL.AR`, 16:9) each time a
title starts. Only that byte changes, after the settings container parses,
and the file is replaced atomically. Turned off, titles start in 4:3 and the
window returns to the 4:3 view. Titles whose renderer implements fixed views
(Mega Man 9) also offer 16:9 and 21:9. Widescreen replaces the former
Settings view control. Mega Man 9 has a separate launcher with its own game
and DLC controls. The window geometry survives title handoffs. F1 opens
in-session settings. Keyboard HOME defaults to A and can be rebound under
Controller; this is separate from typing through the USB keyboard peripheral.
Direct-to-game packages disable the original Wii HOME overlay by default.
F1 still opens the in-session launcher settings. Wii Menu packages retain HOME.

A build made with `-DWIILLR_VISUAL_REMIX=ON` also accepts data-only remix
packages that change the finished picture. It is off by default; see
[VISUAL_REMIX.md](VISUAL_REMIX.md).

An optional shared pre-boot UI is available in the strict native build with
`-DWIILLR_LAUNCHER=ON` (SDL3, native IOS and native graphics required).
Prefix the existing `wiillr-native` arguments with `--launcher`; use
`--launcher-settings` to reopen settings after enabling Skip launcher.
The first supported title is Mega Man 9 (USA). Its boot image must match the
installed ticket/TMD in the copied NAND profile. `--launcher-check` verifies
that identity without opening a window or booting the game.
For a finite guest workload through the packaged launcher's normal Import and
Play controls, use `--launcher-settings --cycles N [MEM1-OUTPUT]`. This is a guest-cycle
budget, not an elapsed-time cutoff; the default interactive session is unchanged.
The optional output uses the existing snapshot/display-capture path.

When a channel declares a separate original program, the engine prepares that
program internally from the same installed title. It verifies the original boot
and content hashes, decodes the declared container, and verifies the decoded
DOL against the program used to generate native code. Only these identities
are compiled into the host; original program bytes come from the player's
backup. Initial Play and ES title handoffs use the same preparation. Direct
program entry supplies the standard Wii SDK processor/memory-mapping boundary;
the DOL still initializes its own stack and operating-system state. Titles
without a separate program keep their original entry stub. Raw original-DOL
reference builds without consumer program identities retain their boot route.

ES launch validation prepares and validates the owned DOL before accepting the
request. Invalid installed content returns an ES error to the active title;
the handoff uses those same verified bytes without reopening content after
acceptance. The build also rejects a product program/content-index description
that differs from the original input receipt.

The segment-register initialization has a separate source from the Dolphin
MSR/BAT/HID constants: the original Nintendo NAND-title processor stub exercised
here. In the supported original Mega Man 9 (USA) boot image, SHA-1
58858c8566a55edeecc6ef9182d76b61c3897142, entry 0x00003400,
0x00003460-0x000034a4 loads 0x80000000 and writes SR0 through SR15 before
transferring control. Keep this architectural entry state for guest segment
register observations; it is derived from original code, not a captured state.
No original program bytes are included in the host.

A WAD-import package starts without command-line arguments and creates fresh
local game storage. On Home, the player selects the original game WAD. The required common key
(16 raw bytes or 32 hexadecimal digits) lives in Settings. A pending WAD import
continues when the key is selected; Play requires both inputs. Optional DLC
accepts multiple matching files or one folder, importing each file serially and
reporting individual failures without dropping later files.
Imports preserve original tickets and metadata and verify decrypted content hashes;
unsupported boot revisions are rejected. No game, NAND or DSP firmware is
included in this package. Standalone imports generate their own local settings;
no NAND backup or console-specific keys are required. Settings > Show original system options reveals original-system
import and file details, hidden by default. This retains the full backup/extracted-NAND route, including its console keys
when needed. It validates the compiled game before selecting a new managed
profile. Importing a WAD selects the standalone profile again without replacing
either profile's native saves. The HLE audio build runs
without DSP ROM/coefficient files using its coefficient-free resampling path.

```ini
[Game]
Import=wad
Boot=title/00010001/57523945/content/0000000a.app
Graphics=gcnllr-native-gx.dll
DspRom=hle
DspCoef=hle
Uid=4096
Gid=12344
Ios=37
```

Fresh profiles reserve the game UID before DLC installation. Existing profiles
reuse their installed UID and retain native progress, licenses and settings.
The first virtual controller pairs automatically through the normal Bluetooth
authentication and key-storage flow. Existing controller pairings are reused.
The shared hidden `disable-home-menu` input mod removes the Remote HOME button
for all four players, including pointer, scripted and development input. It does
not alter guest code or other buttons. Its default is on for game packages and
off for the Wii Menu title. A title can select either policy with
`"DisableHomeMenu": 0` or `1` in its product.json `package` object; the engine's
packager carries that data into game.ini. No launcher control is added. If a
title keeps HOME enabled, the existing return route remains: a standalone host
returns to its launcher when the original Menu is absent, or requests the
installed original Menu when present. That installed-Menu handoff is not
qualified by the direct-to-game policy.

Native IOS provisions an unconfigured network profile as wired Connection 1,
with automatic IP/DNS. It upgrades the former empty generated default; newly
created Menu profiles also upgrade the exact former generated Wi-Fi template.
Other saved connections are preserved. Traffic uses host IPv4 sockets and the
host resolver. The optional virtual wireless driver advertises only the logical
`wiillr` access point when host IPv4 is available; it does not scan the computer's
radio or expose its credentials.
An existing external SSID is preserved and is not reported as associated with
that virtual access point. The connection-test flag stays unset until original
software completes its test. TCP/UDP, asynchronous DNS and virtual scan packets
have component coverage. Original Menu AP selection and Internet success remain
unqualified; AOSS pairing, SSL and WiiConnect24 network services are unsupported.

The legacy prepared-data package is also supported. Place
`game.ini`, the graphics service and its runtime DLLs, the CMake-staged `assets`
directory, DSP ROM/coefficient files and a prepared NAND template beside the
executable. All manifest paths are relative to that directory, so the package
can move and does not depend on the current working directory:

```ini
[Game]
Nand=seed/nand
Boot=title/00010001/57523945/content/0000000a.app
Graphics=gcnllr-native-gx.dll
DspRom=system/dsp_rom.bin
DspCoef=system/dsp_coef.bin
Uid=4107
Gid=12344
Ios=37
```

Use the installed title's actual UID and TMD group ID. The template must have
the copied-profile marker and valid installed boot content, ticket and TMD.
First launch validates a staged copy before publishing `nand` in the per-user
Mega Man 9 preferences directory. Later launches reuse it without merging the
template over saves or imported licenses. Package updates preserve the same
preferences directory; `WIILLR_USER_DIR` can select an explicit one. Use a fresh
template for distribution, keeping QA progress and local path sidecars out of
the package. Packaged runs write `game.log` there and omit developer RAM and
scanout dumps. Bare `--launcher-settings` forces the launcher open, while bare
`--launcher-check` validates the package without opening a window. Original
positional command-line QA remains supported.

Window scale, fullscreen and audio settings use the shared launcher INI store
under the platform's per-user Mega Man 9 preferences directory. An existing
`WIILLR_USER_DIR` overrides that directory. Host audio delivers the guest's
AI DMA PCM through recomp-audio-core to an SDL3 output stream at the device
rate. Delivery never blocks the guest: VI field pacing (recomp-presentation-
core's frame pacer) owns the cadence, and the bridge absorbs clock drift.
`GCN_AUDIO=0` and `GCN_AUDIO_MUTE=1` remain available for silent automation. Native NAND saves
stay in their existing profile. Keyboard/gamepad source, device selection,
deadzone and button remaps reach gameplay and persist in the same INI store.
The original D-pad assignments also accept the left stick; remapping or
unbinding a direction removes that alias. Mouse IR and its A/B buttons remain
available. F1 opens the shared settings during play. The game pauses behind
them; Resume or closing the settings window returns to the same point, while
Quit Game exits. Display, input and host volume edits persist and apply when
resuming. With the native MM9 frame provider, Mods > Widescreen offers adaptive
Fit to screen, 16:9 and 21:9; turned off, the view is Original 4:3. Fresh
selections default to Fit to screen; saved choices persist. Resume preserves a manually resized window.
The standard foreground loader's margins read mutable world metatiles directly,
with level rectangle bounds. Other layers use the game's cached maps. A native
animation emitter preserves the CPU-visible sprite queue while retaining full
coordinates for margin sprites. The health meter retains its left-edge inset
in widened views, using the original HUD wrapper's queue provenance. The host
view follows the original screen color level, including fades; Original mode
retains the original layout. The weapon screen stays centered, and modal layer
reuse releases the parked world's camera binding. The stage scanner widens its
horizontal admission, retention and respawn bounds with the selected view,
preserving vertical/room bounds, once-only flags, allocation and original AI.
Other layer types, broader world/bounds coverage, actor-specific culling and
additional HUD/menu routes still need qualification.
Rasterization uses prepared native atlas/map spans and per-frame RGB565 palettes;
it resolves guest addresses before the pixel loops and observes next-frame edits.
The Internal resolution setting selects an independent GPU raster for native
geometry and effects, from Original (1x) through 16x where supported. It uses
the same prepared draw stream and preserves the original EFB, guest copies
and CPU observations. The bitmap compositor and source artwork retain their
logical detail. Each display generation retains its own raster resolution;
saved preferences apply at boot and on resuming settings. Whole-title upscale
performance and broader renderer coverage remain unqualified.
F10 presses the virtual console's Sync button for first-time Remote pairing.

The Mods page offers two optional Mega Man 9 controls, both disabled by default.
With the installed Proto Man DLC, character switching exchanges Mega Man and
Proto Man on a short Select press; holding Select for two seconds opens the
original records screen. Each character keeps separate health, weapon energy
and selected weapon during the session. Original respawn initialization resets
these pools; lives, acquired weapons and game mode remain shared. Switching
waits for a safe standing position. Quick weapon switching uses L1/R1 to cycle
only acquired weapons, or Q/E with keyboard input. Bind these actions under
Controller. The default Home binding is L2; explicit saved bindings persist.
Mod changes during play take effect after restarting the game.
Native saves retain the original mode's character and helmetless choice, so
they also load with character switching disabled.

Wii low-level static recompiler, sharing GameCube compiler and device foundations
with gcnllr. Initial targets are the original Startup Menu and Mega Man 9.

The original Startup Menu development target reaches its Startup Disc prompt
with live rendering in discovery and static PPC development builds. It is
separate from the packaged 4.3U Menu and Mega Man 9 native consumers described
above; its complete input, audio and title lifecycle remain development work.
Native acceptance requires zero interpreter execution and unresolved native
misses. Development discovery and maintained LLE references remain separate
from accepted native execution. HLE/LLE service selection happens at build time.

The CMake build consumes pinned shared PowerPC, machine/device and DSP packages.
Its current products include the compiler, reference contract tools and a
bounded Wii discovery executable. The discovery build interprets original
guest code with explicit counters and content-identified misses; it is not an
accepted native menu or game runtime. An optional `wiillr-native` target runs
compiled, content-verified PPC pages with linked, counted interpreter fallback. It
preserves physical, cached and uncached execution PCs; captured code is never
used to initialize the machine. This alone does not qualify its IOS/DSP paths.
Initialize
dependencies with `git submodule update --init --recursive` before configuring.

The player IOS provider is host-native HLE. Unsupported device opens return
IPC_ENOENT (-6); unsupported generic operations return IPC_EINVAL (-4).
ISFS retains its own invalid-operation result (-101). These replies follow the
ordinary IPC ACK/completion path, are counted in the exit report and never
claim successful work. Invalid transport or memory contracts remain explicit
terminal failures. Developer request messages are bounded to the first eight
declines; totals continue counting after that.

`tools/wii.py` verifies the NAND title's boot content against its TMD and runs
`wiillr-discover` from a documented IOS4 v3 NAND-title memory boundary. The
original PPC entry code initializes the processor and installs its own vectors.
Boot0/1/2 and IOS execution are outside this development boundary. Required
unimplemented device/service operations stop execution. No successful IOS
responses or captured machine initialization are substituted in the default
provider-free build. `WIILLR_IOS=native-development` selects an experimental
native resource/IPC provider with explicit identity and operation accounting.
It allocates/releases STM descriptors and holds event-hook requests until a
modeled hardware event occurs; unsupported service operations stop
before acknowledgement. Original ARM execution and a functioning LLE service
counterpart are not yet qualified for this native route.
`WIILLR_IOS=original` separately selects the original-code development engine.
The consumer attaches a `WiiIosLle` context to `WiiMachine.ios_lle`, borrowing
the PPC's physical MEM1/MEM2 and IPC mailbox. Existing device scheduling advances
the ARM interpreter at the 729:243 MHz clock ratio; ARM stores publish through
the PPC reservation and code-invalidation observers. The engine does not call
the native service provider or manufacture IPC results. Missing hardware stops
explicitly. `wiillr-starlet-discover ORIGINAL-IOS MAX-STEPS [ORIGINAL-OTP]`
also supports this exception-enabled original execution. OTP input must contain
exactly 128 original bytes, and an actual fuse-data read fails when it is absent.
ROM-free tests cover exception returns and shared-memory/mailbox wiring.
A bounded ES open, ticket-view query and close sequence has matching native
and original-IOS IPC coverage. Full original-IOS title startup remains
unqualified.
The native disc resource borrows the shared device for register queries,
interrupt controls and resets. It does not replace drive state with canned
successful reads.
With `--nand-profile`, the launcher creates or reuses a verified writable copy
of the supplied NAND and checks that original files stay unchanged. Native FS
operations use the adapted Dolphin host backend with persistent metadata,
caller permissions and profile confinement. UID/GID come from the supplied
UID table and boot TMD. Supported ES queries use that boot context; unimplemented
operations still stop discovery. This development backend requires C++23 and
retains its upstream GPL license in `third_party/dolphin-ios-fs`.
Active-title ES content open/read/seek/close resolve real TMD indices and shared
content mappings. Reads publish their bytes through the CPU memory interface.
`--native-ios37` explicitly selects an experimental IOS37 memory/service boundary
for titles requesting it; it executes no original IOS37 ARM firmware. The title's
requested IOS is retained, and unsupported requests still stop execution.
Ticket views preserve the installed metadata without claiming authentication.
Usage-limit queries support unrestricted tickets and reject unimplemented
restricted-ticket accounting. STM slot-illumination settings update the modeled
GPIO state; network RTC synchronization retains the guest counter without
inventing UTC or persistent clock data.
The native Bluetooth transport adapts licensed Dolphin/RecompCore HCI and
L2CAP code through explicit RAM and asynchronous IPC interfaces. Controller
configuration supports readback/reset. A virtual base Wii Remote supplies buttons,
acceleration and infrared reports through the actual HID channels. Console Sync
and remote pairing use guest discovery, PIN exchange and persistent controller
key storage beside the copied NAND; an existing SYSCONF is not overwritten.
The native virtual endpoints model unit-key agreement rather than Broadcom radio
cryptography. Report modes 0x30 through 0x37 carry the requested combination
of button, acceleration, IR and extension data. A connected Nunchuk supplies
stick, acceleration, C and Z input. Firmware uploads and unimplemented USB
operations stop explicitly. See `third_party/dolphin-bluetooth` for provenance
and licenses.

Under **Settings ? Audio**, **Wii Remote sounds on PC** is on by default.
This saves `WiiRemoteAudioFallback` in the `Sound` section. If the assigned
controller has no usable speaker, the game mixes that Remote's PCM or Yamaha
ADPCM sounds into its regular audio output. Turning the setting off silences
those sounds when no controller speaker is available. Game music and effects
continue. Each Remote follows the game's volume and pause state.

On Windows, WASAPI looks for an active speaker belonging to the assigned pad.
It must match the same Windows device container and have an unambiguous
playback name. For a wired DualSense or DualSense Edge the device must expose
four audio channels and accept the speaker routing command. Only the front
right channel receives Remote audio. Wireless DualSense connections, other
audio backends and ambiguous devices use the saved fallback preference.

For bounded development input, `WIILLR_INPUT_SCRIPT` names sorted lines containing
`guest-cycle button-mask-hex [present [pairing [camera-x camera-y pointing]]]`; `WIILLR_SYNC_CYCLES` schedules
one console Sync press. These feed device input without changing guest flags.
`--interactive` opens a normal window with normal audio; automated runs remain
hidden and silent. `--audio-output muted` exercises the real host device without
speaker output. `--window-title` sets the clean game caption. Visible controls
use arrows/left stick for the sideways D-pad, X/South for 2, Z/East for 1,
Enter/Start for Plus, C/West for A and A/L2 for HOME. Hold D/right
trigger to enter virtual-remote pairing and press the console Sync button.
I/J/K/L or the right stick move the virtual pointer. Physical-device ownership
and the owner-facing interaction route still require qualification.

The machine reuses the shared PI, VI, MI, AI, EXI, SI and DI implementations.
The GPIO AV encoder bus clocks real I2C transactions into a register bank;
unaddressed devices NACK, and reads of unimplemented register state stop.
Analog output conversion and register-driven presentation are not yet qualified.
CP/PE and the gather pipe feed the same shared native GX service using explicit
MEM1/MEM2 callbacks. `WIILLR_GX=native-development` and `--gx-library` enable
that development composition; the default build stops when it needs a renderer.
`WIILLR_GX=software` with `--gx-software` selects the independent CPU GX
command decoder and rasterizer. This reference build consumes the actual FIFO,
resolves textures, palettes, arrays and display lists in MEM1 or MEM2, and writes
EFB copies to their physical RAM bank before PE completion. VI selects the real
RAM scanout; the existing TCP `frame` command captures it without a GPU service.
Aligned CPU EFB color/depth peeks use the selected renderer and the PE alpha-read
mode. Combined accesses and CPU EFB pokes remain unsupported.
It runs serially, ignores GPU backend environment selections and supports a
portable scalar path. It is a headless correctness reference rather than an
interactive performance configuration.
For a software-rendering failure, `GCN_GX_TEV_CENSUS=1` and
`GCN_GX_DRAW_STATE=1` enable the existing draw records;
`WIILLR_SOFTWARE_GX_STATE=<path>` writes those records and copy registers at exit.
Audio DMA uses shared paced transfers and records retired PCM. The shared host
sink supports opt-in output and bounded WAV capture for the exercised 32 kHz
route. A rate change with this sink attached stops explicitly. Headless runs
remain muted. These components do not establish menu compatibility.
Wii clock selection preserves the existing GameCube defaults. The DSP engine is
selected at build time with `WIILLR_DSP`; development interpretation and static
AOT catalogs remain separate builds. DSP ROMs/coefficient data must be supplied
locally. Rendering, audio delivery, IOS services and title compatibility remain
in progress.

Experimental `WIILLR_DSP=hle` builds reuse the pinned DSPHLE implementation
through the same shared engine contract. Configure `WIILLR_DSP_DONOR_SOURCE`
with the RecompCore checkout and `WIILLR_DSP_HOST_SOURCE` with its BlueWake host
adapter checkout; `WIILLR_DSP_FMT_SOURCE` optionally supplies matching fmt
sources. The build derives its console-aware adapter without editing either
donor. Wii MEM2 is supported and unknown DSP tasks stop explicitly. This
selection requires its own title/audio qualification. A bounded MM9 load/Magma/
shooting replay matches AOT's complete PCM, stock scanout and captured mailbox/
interrupt order. Other routes and the final audio handoff remain open. The separately selected
AOT and development interpreter remain available as LLE references.
`WIILLR_DSP_TRACE=ON` builds a bounded mailbox/control/IRQ trace into the DSP
transport for protocol QA. It records at most 512 events to the existing log;
the normal build compiles it out.

`WIILLR_PACING=field` (default) paces the host at the VI device's field period.
`WIILLR_PACING=none` builds the unpaced configuration used for throughput
measurements. Development runs may also set `WIILLR_UNPACED=1` to disable only
the host wait in a field-paced build. Normal launches remain paced by default.
Pacing uses a monotonic clock without changing guest cycles or
skipping frames. Resuming a paused TCP session starts a fresh host deadline;
ordinary late fields retain the accumulated deadline to avoid timing drift.
Windows uses a high-resolution waitable timer when available, with portable
sleep as the fallback. The full audio and sustained pacing gate remains open.

`tools/prepare_ppc.py` validates an original-title discovery's input, journal
and code-page identities before using the shared Broadway compiler. Pass its
private `generated` directory as `WIILLR_PPC_GENERATED_DIR` to build the native
target, then select `--ppc-mode static` in `tools/wii.py`. That mode's bounded
budget counts guest cycles; discovery counts interpreted instructions.
The separate `wiillr-native-discover` target permits counted interpreter misses
for bring-up (`--ppc-mode mixed-discovery`). It cannot establish native acceptance.
Repeat `--capture` during preparation to combine verified loader and later title
code variants with matching title/profile identities.
A disc product can declare its verified scheduler save call and context
loader RFI using `WIILLR_DISC_THREAD_SAVE` and `WIILLR_DISC_THREAD_RFI`.
With both bindings, the HLE deadline build derives a function catalog from
the original DOL during compilation. The shared PowerPC generator checks the
SDK instruction patterns. A partial declaration or wrong input fails at
configuration. The development-only `WIILLR_FUNCTION_SOURCE_DIR` permits
testing a provider upgrade against an existing verified page catalog.
Player builds use one pinned PowerPC source.

The shared GC/Wii execution owner keeps suspended callers and nested IRQ
frames on cooperative fibers. The guest SDK still selects the next thread.
A modified body or discarded return token cannot resume its old host stack.
Unbound instructions retain the checked page and counted interpreter routes.
The machine owns elapsed time and every hardware deadline. CPU work,
read-only poll skips and checked-page time are separate observations.
The paused fingerprint's `shared_functions` reports service, checked
execution, actual same-stack landings and exits. DSP slots and updates
distinguish a scheduled budget from work requested by the selected engine.

The Wii Menu's Mods page includes an independent **Diagnostics and input
recording** control, enabled by default. Its saved choice is separate from
display and channel-library settings. Accepted Remote inputs, including their
slot, pointer, acceleration and Nunchuk values, are recorded with guest cycles
under the profile's `diagnostics` directory. These are diagnostic event logs,
not execution snapshots or a cross-build replay format. Each segment is bounded
to 16 MiB; output failures or a full queue are reported without rejecting input.
Turn recording off and on to begin another segment.

`WIILLR_CONTROL_PORT` enables a loopback-only, nonblocking development interface;
`WIILLR_CONTROL_PAUSED=1` parks before the first instruction. `tools/wii_control.py`
provides `status`, `pause`, `run [guest-cycles]`, `input mask [x y pointing present
pairing]`, `sync`, `read hex-address byte-count`, `write hex-address hex-bytes`,
`frame` and `quit`. `status` includes the active title ID. Paused `game-actions`
sets artificial previous/next weapon buttons (bits 0/1), while `gameplay-mods`
reports their session state. Paused `raster` reports the actual internal render-target
dimensions when the native resolution service is attached. With the shared
launcher attached, paused `settings` opens the same in-session settings.
Paused `review show 100` reveals the MM9 window
in windowed mode at normal host volume; `review hide 0` parks it silently for
scenario setup. These commands affect the current process's window and gain,
without advancing guest execution. Frame capture drains actual GPU work without advancing guest
time; `--frame-output` optionally saves a PNG using Pillow. RAM commands reject
MMIO and out-of-range requests. A pause preserves guest time and device state.
`mouse mask x y pointing present pairing` uses image coordinates from 0 to 65535
through the same aspect-aware camera mapping as the host mouse. `input` retains
raw IR-camera coordinates for controller-level checks.

For page attribution only, enable both GCN_COST_RING and WIILLR_PAGE_COST.
The cost-pages command reports cumulative sampled entries, host nanoseconds,
cycles, MMIO operations and retired native instructions per physical page.
The top list ranks up to 128 sampled call sites since the previous query.
Each entry gives the guest PC, link register, sample count, cycles and host
nanoseconds. The bounded table reports dropped entries in missed. Treat the
link register as a hint because it can change before a page transition.
The host time includes synchronous services. Disable page sampling for
timing comparisons because reading the host clock changes the measured cost.

For a prepared battle or other scripted scenario in recomp-qa-panel, use
the optimized development build and a fresh, seeded profile. Run the normal
launcher through its hidden Play action. Set WIILLR_INPUT_SCRIPT to the
recorded controller route and WIILLR_REVIEW_BUILD to the panel's JSON build
identity. Bind the executable, renderer, input image, profile seed and route
to that identity. Use a dedicated WIILLR_CONTROL_PORT for diagnostics.

The panel supplies the review endpoint and the at_launch preparation object.
Its unsigned integer fields are title (Wii title ID), until (guest cycles),
field (expected VI field), and scanout (FNV-1a64 of the VI framebuffer from
the paused fingerprint command, converted from hex). Preparation is silent.
The runtime verifies the field, frame and button release before showing the
window paused, switching to live input and restoring normal audio. A mismatch
reports a failed scene. Resume uses the machine pause control. Restart
relaunches the same candidate with the recorded setup. Refresh the route
and fingerprint after changing the build or its inputs.

`wiillr-starlet-discover` loads the original IOS4 ARM ELF at its kernel-entry
boundary using the pinned ARM core. Its development bus covers big-endian
MEM1/MEM2/SRAM, CP15 cache maintenance and ARMv5 section/page translation with
domain/access checks. PPC execution is excluded from this isolated route;
programmed PPC protection bounds still need enforcement in a combined machine.
Unimplemented hardware and exception routing stop discovery. It does not
establish a working IOS service provider or accepted static ARM execution.

## Guest data faults

Unmapped PPC data reads and writes raise a precise guest DSI. The failed load
does not supply a value, update-form instructions retain their original base
register, and later instructions do not run before the handler. A guest handler
can return with `rfi` and resume eligible compiled code. A missing handler stops
with a diagnostic. Device register handlers and scheduled device work suspend
CPU-access attribution. Their failed bus operations return to the innermost
host operation without throwing through C device/domain callbacks. DI INQUIRY
rejects an invalid DMA destination with DEINT; IOS rejects a failed request with
its existing -4 error result and completes the normal request/ACK transition.
An unhandled host/device bus error stops loudly. Out-of-scope reads and writes
also stop with a diagnostic instead of throwing an uncaught guest fault.

Instruction fetch and speculative cache-loop lookahead do not use the data
bus. An unbacked or unaligned executed fetch retains a loud-stop floor, not
an ISI implementation; unavailable lookahead simply declines batching. Faults
charge the full faulting instruction cost. The guest invocation restores its
prior cost scope on unwind and attributes interpreted execution to GUEST.

The Wii guest invocation boundary uses C++ exception propagation through C
generated/interpreter frames, with `-fexceptions` on GCC/Clang and `/EHa` for
MSVC C++ frames. These options belong to the Wii targets; changing them requires
recompiling existing native objects. C++ service destructors run during a fault.
Both schedulers require generated cycle publication at memory-helper calls.
Consequently, lockstep static-catalog builds publish a more current cycle count
at MMIO than the earlier implementation; the ordering remains deterministic.
The exit report counts faulting interpreter attempts separately and includes
them in the interpreted instruction total. Development rings record the DSI;
player builds keep rings and control listeners disabled.

The optional `test_wii_guest_fault` target compiles an original synthetic DOL
with the selected page compiler. It checks generated and interpreted loads and
stores, update-register and SRR1/MSR precision, handler return to compiled code,
nested host/guest cleanup, device-domain retirement after a rejected operation,
DI DMA errors, a real invalid IOS reply under deadline scheduling, out-of-scope
reads, nonfaulting fetch/lookahead, and missing-handler failure. It is excluded
from the default build.

The optional external-control RID facility is separate from this data-bus path.
Wii installs no `external_read32`/`external_write32` provider, so EAR-enabled
`eciwx` retains the shared runtime's existing zero-return floor. This change
does not implement that facility or establish that it is unreachable.

## Inspect private inputs

Supply firmware, NAND, keys and title content locally. `private/` is excluded
from Git. Original assets and native saves must remain unmodified; runtime NAND
writes will use isolated profiles.

```powershell
python tools/wii_inputs.py nand private/firmware/nand-import/extracted_nand
python tools/wii_inputs.py wad 'private/firmware/Wii Startup Menu.wad'
python -m unittest discover -s tests
```

Inspection reports title identities, required IOS and content integrity. Parsing
a TMD does not verify its signature; reading a WAD does not decrypt or validate
its encrypted contents. These checks do not establish boot compatibility.

`tools/install_wad.py` can prepare verified decrypted contents in a marked NAND
copy using a separately supplied private common-key file. Its optional Python
dependency is listed in `tools/requirements-inputs.txt`. It preserves existing
native progress and original ticket bytes. Signatures remain unverified, and an
explicit offline key-index override is recorded separately from the ticket's
selector. Offline preparation does not establish native ES import or launch.

Format references: [title metadata](https://wiibrew.org/wiki/Title_metadata),
[WAD layout](https://wiibrew.org/wiki/WAD).

`WIILLR_NATIVE_OUTPUT=ON` selects guarded immutable output for the native MM9
frame owner. Windows x64 uses page-backed MEM1: an actual CPU, DMA or host
pointer access materializes the real GPU generation on the machine thread.
VI can present an unchanged owned generation directly. GPU workers never write
guest RAM. Copy publication invalidates reservations and executable identities;
later byte materialization is only a representation change. MEM2 keeps eager,
bank-qualified copies. Other hosts retain the functioning eager output floor.
The option defaults off and does not change audio, guest timing or pacing.
The GPU service's separate `GCNLLR_NATIVE_OUTPUT_SUBMISSION=queued` selection
records immutable copy buffers and queues copy encoding, scanout and host margins
together. Actual CPU observations and physical completion still wait. Its default
`serial` mode remains available; queued MM9 qualification does not qualify other titles.

### Native IOS presence metadata

`include/wiillr/native_ios.h` is the single catalogue of native IOS title IDs
and revisions. Both native boot/reload acceptance and ES presence consult it.
When neither an installed ticket nor a TMD exists for a catalogue entry, the
native provider answers the SDK's ticket-view count/views and stored-content
count/IDs queries in host memory. A partial or malformed real installation
takes priority and retains its existing error behavior. Other title IDs retain
their ordinary installed-NAND behavior. Original-IOS builds do not use these
native answers.

The metadata ticket view has version0, the provider title ID and revision;
other fields are zero. It contains no signature, key or device identity and is
not an original entitlement. Stored-content queries describe one host
implementation with identifier0; they do not promise an ARM content stream.
Content open/read, full signed metadata and content-hash checks still require
the original installed bytes. No ticket, TMD, content or UID entry is written.

The first substitution for each title in a session logs
`reason=native-provider WARNING not-installed-in-backup`. The exit summary
records query and distinct-title counts. `native_presence()` in `src/fs.cpp`
is the single policy decision point where a future require-real setting would
belong; no such setting currently exists. A session spans Menu/channel handoffs.

### Startup mods

A title with a verified controller-warning hook can append the engine's
`wii.startup` package and feature through `wiillr/startup_mods.h`. The engine
owns its default-on setting, persistence, launcher text and session latch.
Unsupported titles do not register it. The title owns screen identification
and the original transition to its first logo; no generic timer or synthetic
button press skips arbitrary startup screens. Turning the mod off retains
the original path, and changes during a session apply at the next launch.
