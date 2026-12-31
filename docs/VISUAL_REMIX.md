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
- With a package enabled and a graphics service that has the native picture
  extension (`gc_wii_native_picture_get_api`, `include/wiillr/native_picture.h`):
  the core gets the picture that service is about to show, at the size it shows
  it, with title margins and the selected internal resolution. The remixed
  picture is shown at its own full size. Any size with the same shape works;
  another shape is not shown, and one line says so.
- With it the core also gets the depth and the HUD of that same picture:
  - `depth_01` is the distance from the eye, 0 at the near and 1 at the far
    plane, from the EFB depth at the display copy, before the copy clears it and
    before the HUD was drawn. A picture without perspective draws (2D, menus,
    movies, bytes the CPU wrote) has depth 0 everywhere.
  - `hud_mask_argb` marks the pixels that orthographic draws made after the last
    perspective draw changed. Nothing is guessed from colors.
- Without the extension, which is the case with the graphics service this
  repository pins, only the console-size scanout (XFB, YUY2) is in reach. It is
  remixed only while that is all the player would see. With title margins, or
  with Mods > Internal resolution above 1x, the normal picture is shown and one
  line says so: a remix never lowers the resolution. There, depth is 0
  everywhere, pixel pairs the core left alone keep the guest's exact bytes, and a
  larger remix picture is averaged down to the scanout.
- The guest's memory is only read.
- The core is created in 3D mode. The draw list is empty and no matrices are
  submitted.

## Limits and safety

- Presentation only. Nothing here writes guest memory, advances a device, or is
  saved in a state. Game logic, saves and scanout captures see the unmodified
  picture.
- Each remixed picture is read back from the GPU and uploaded again, on top of
  the core's own time. Picture, depth and mask are taken together. The machine
  thread waits for the read. The core then works on a thread of its own while the
  game goes on. The picture is presented as soon as the core is done, at the
  latest before the next field.
- When the game keeps being late (a quarter of the pictures in three blocks of
  60 running) while reading, remixing and presenting one takes more than 60% of a
  field, the adapter reads ahead: the renderer begins to read the
  next picture, with its own depth and mask, while the core still works on the
  last one. Each picture is then presented right after the next one was begun, about one field
  later than its own scanout, and the core has a whole field for it. At most one
  picture waits for the core. If the core falls further behind, the game waits,
  so a picture is never later than the second field after its scanout. The
  adapter goes back after ten blocks running in which reading, remixing and
  presenting together took less than half of a field, and asks for twice as many
  after each return. Without pacing nothing is read ahead.
- No picture is skipped or shown out of order, except those dropped when a state
  is restored, the package is switched off or the session ends.
- `hd_scale` multiplies the size of the picture the renderer shows, so with
  Mods > Internal resolution above 1x the core works on far more pixels than
  the window may have. The adapter shows what the package asks for: the core's
  API has no way to tell it a largest useful size.
- A HUD drawn before a texture copy in the middle of a frame is not in the mask,
  and a menu drawn with a perspective projection counts as part of the scene.
  An overlay that changes more than half of the picture (a fade) is not masked.
- Depth follows the projection most perspective draws used. Title margins have
  depth 0. A picture copied to the display in several bands has no depth.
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
  recording core and a recording renderer. Inactive does nothing. With the
  picture extension: picture, depth and mask arrive unchanged, 2D is flat, the
  output is presented at full size, every refusal shows the picture as it was
  read, the game goes on while the core works, the last service before a field
  waits, and the capture stops with the remix. Reading ahead: when it starts and
  ends, order, planes of one picture together, at most one waiting, a change of
  size, a failed read, a restore, device loss and switching off. Without it: the engine's own decode,
  untouched pixel pairs stay bit-exact, and it stands down for margins and
  higher resolution. Guest memory is never written; device loss.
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
