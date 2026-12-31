# Visual Remix

Visual Remix is an optional presentation adapter for
[recomp-remix-api](https://github.com/RetroPortingToolKit/recomp-remix-api).
A remix changes the finished picture only. It is off by default twice over: the
adapter is not compiled unless a build asks for it, and a build that has it does
nothing until a player enables a remix package in the launcher's Mods tab.

## Building

Add `-DWIILLR_VISUAL_REMIX=ON` to the CMake definitions of a build (with the
title tool: `--cmake-definition WIILLR_VISUAL_REMIX=ON`).

The option needs the `external/recomp-remix-api` submodule. No other build
needs it, and it is not one of the required providers in
`tools/build-inputs.json`. If it is missing, configuring stops with the command
to run:

```sh
git submodule update --init external/recomp-remix-api
```

A build without the option contains none of the adapter and needs no extra
checkout. With the option, one of three implementations is linked at build time:

| Setting | Linked | Effect |
| --- | --- | --- |
| (default) | `recomp-remix-api::stub` | No core. An enabled remix package prints one notice and the game runs normally. |
| `WIILLR_REMIX_SAMPLE_CORE=ON` | `recomp-remix-api::sample_core` | Small public CPU sample, for tests. |
| `RECOMP_REMIX_CORE_DIR=<path>` | the core at that path | A separately distributed core. A wrong path stops configuring. |

Configuring prints which one was chosen, for example
`wiillr: Visual Remix linked: recomp-remix-api::stub`. Nothing is loaded at run
time: there is no search path, no environment variable, no settings key and no
command-line flag.

The linked application is distributed under the GPL (see
[LICENSING.md](../LICENSING.md)). A core linked into a build you distribute
must be offered under a GPL-compatible license, and its source must be offered
with the build. The public stub and sample core are MIT.

## Packages

A remix is a data-only `.rmod` package for the engine mod catalog: a normal
`manifest.toml` plus a `remix.json` (and its data files) at the package root,
as described in recomp-remix-api's `docs/REMIX_PACKAGE_FORMAT.md`. The manifest
names the trusted plugin `wiillr.visual_remix`:

```toml
[[feature]]
id = "visual-remix"
name = "Visual Remix"
group = "Display"
default_enabled = false

[[plugin]]
feature = "visual-remix"
id = "wiillr.visual_remix"
```

The usual catalog rules apply unchanged: the target must match the game ID and
the SHA-256 of the original image, and the archive carries no code. An
executable built without the adapter does not know the plugin, so an enabled
remix package cannot be committed there ("The executable does not provide this
trusted plugin") instead of being ignored. The remix core checks the `game_id`
inside `remix.json` again and fails closed on a malformed file, an unsupported
version or a path that leaves the package.

The remix starts when the launcher commits the selection and starts the game
(PLAY, or Resume from the in-session window). A start that skips the launcher
commits nothing, so no remix runs there.

## What the adapter does

- With no remix package enabled: nothing is created, logged or probed. The
  scanout hook in `wii_gx_tick` is one null check.
- With a package enabled: at each VI scanout the console's finished picture
  (the XFB, YUY2) is decoded with the same conversion the engine's own scanout
  captures use and handed to the core as an ARGB frame. If the core changes it,
  the changed picture is given to the renderer for that scanout instead of the
  guest's bytes. The guest's memory is only read.
- Pixel pairs the core left alone keep the guest's exact bytes. Changed pairs
  are encoded back to YUY2, which carries one color sample for two pixels.
- The renderer takes a console-size scanout. A remix picture that is a whole
  number of times larger is averaged down to it. Any other size is not shown,
  and one line says so.
- Margins a title draws beside the scanout (widescreen) are part of the picture
  the core gets. The adapter keeps a copy of each margin view the renderer
  accepted, by display buffer, and puts it around the scanout. The remixed
  wide picture is handed to the renderer with the display aspect set to its
  shape for that scanout, unless the title set the aspect itself.
- The core is created in 3D mode and gets the frame size with an empty draw
  list each frame. See the limits below.

## Limits and safety

- Presentation only. Nothing here writes guest memory, advances a device, or is
  saved in a state. Game logic, saves and scanout captures see the unmodified
  picture.
- Frame only. The host renderer is a separately loaded graphics service. It
  does not expose a read-only description of what the picture is made of, so
  no draw list, depth, matrices or HUD mask are submitted. Submitting them
  would need the service to export, for each display copy: the retail draws
  with their screen bounds and texture identity, the EFB depth as it was at the
  copy, and the projection in use.
- Console resolution only. The remix works on the 1x VI scanout. With
  Mods > Internal resolution above 1x, a remixed scanout is shown at 1x; a
  scanout the core leaves unchanged is shown as the renderer has it.
- A view with title margins has to fit one scanout, so it is squeezed to the
  console's width and shown at its own shape. It loses horizontal detail: a
  856 column view becomes 640 columns.
- Margins are used as the title drew them. The renderer's vertical copy filter
  is not applied to them.
- Builds with `WIILLR_NATIVE_OUTPUT` keep scanouts on the GPU when they can.
  Those scanouts have no bytes in memory and are shown unremixed. One line says
  so.
- The single scanout re-presented after a save state is restored is shown
  unremixed.
- This engine has no netplay or rollback sessions, so there is no match in
  which a remix could run. A remix never changes what the guest computes or
  sends on its own network connections.
- If the core loses its GPU device, the adapter logs
  `[wiillr_remix] Visual Remix disabled after GPU device loss. Running normally.`
  once, drops the remix and keeps presenting the normal picture.
- `wii_remix_format_build_version` adds the core's tag to a version text
  (`0.1.2+remix-core-1.0.2`) only when a core is linked. With no core it
  returns the caller's text untouched. The engine itself shows no version text,
  so nothing in this repository calls it yet.

## Tests

The option adds these to CTest:

- `wii_remix_scanout_capture`: the real `wii_gx_tick` scanout path with a
  recording core and a recording renderer. Inactive does nothing; the core gets
  the engine's own decode of the scanout and an empty frame description; the
  renderer gets the guest's bytes or the remixed ones; untouched pixel pairs
  stay bit-exact; guest memory is never written; other picture sizes; title
  margins and the display aspect; device loss.
- `wii_remix_stub_notice`: the default link. Notice path and untouched version
  text.
- `wii_remix_sample_packages`: the public sample core. The sample pack, the
  three malformed packs, a missing pack and a pack for another game.
- `wii_remix_mod_catalog`: the whole route through the real mod catalog with a
  package on disk: off, on, off again, and fail closed.
- `wii_remix_mod_catalog_without_adapter`: the same catalog built without the
  adapter refuses the enabled package.
- `wii_remix_core_packages`: the adapter test against `RECOMP_REMIX_CORE_DIR`
  when one is given.
