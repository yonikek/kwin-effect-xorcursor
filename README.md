# kwin-effect-xorcursor

XOR cursor effect for KDE Plasma

![IMG_20250527_210735](https://github.com/user-attachments/assets/3a3eeba0-4e56-4925-897c-e3607c03f8bf)

## Improvements over the master branch

- **Only the opaque parts of the cursor are inverted.** Master XORs the whole
  cursor image, so shadows and anti-aliased edges half-invert the desktop
  beneath them. Every pixel below the *Invert Threshold* (default: fully
  opaque) is now drawn the way the cursor theme made it, which keeps shadows
  and soft edges intact while still inverting the cursor body.
- **Colorspace correct, including HDR.** The inversion blends a mapped
  reference white (W - D) instead of logic-op XOR, so it works on SDR and
  float/HDR framebuffers alike; a clamp pass keeps over-bright pixels from
  going negative and is skipped on fixed-point buffers where it isn't needed.
- **Cheap repainting.** A mouse move repaints only the footprints the cursor
  leaves and enters; the area under the cursor is recomposed through the
  normal damage mechanism instead of re-rendering the whole scene (master
  repaints the entire screen on every mouse movement).
- **One draw call per pass.** All inverted regions of the cursor are batched
  into a single static vertex buffer per output scale, so the number of
  rectangles in the mask doesn't affect the number of draw calls.
- **Multi-monitor and fractional scale safe.** The cursor is positioned in
  global coordinates (like KWin's own cursor effects), so outputs that don't
  start at (0,0) are handled. The mask is cached per output scale, rounded
  outward without overlaps, and outputs that don't contain the cursor are
  skipped entirely.
- **Handles cursor shape changes.** When the cursor image changes (resize
  handles, busy spinner, ...), the previous shape's footprint is invalidated,
  so no stale inverted pixels trail behind.
- **Application-provided cursors.** Cursors an application supplies itself, such as a
  VM viewer passing on the guest's cursor, can be left alone: with
  *Also invert cursors provided by applications* off (`InvertClientCursors=false`),
  KWin draws them exactly as the application made them. Theme cursors are always
  inverted. Default: off; turn it on to invert application cursors as well.
- **Adaptive outline (opt-in, off by default).** Plain inversion disappears on
  mid-grey or finely mixed backgrounds. With *Draw a black or white outline that
  contrasts with the background* on, the inverted cursor gets an outline (width
  1-4 logical pixels) that is black on light backgrounds and white on dark ones, so
  the cursor is never lost. It copies the small area under the cursor into a
  texture once per frame and draws the result in a single pass, with the inverse
  computed in the display's own encoding (gamma-like and linear/HDR buffers; other
  encodings such as PQ fall back to plain inversion). Translucent cursor parts are
  not drawn while it is on. When the option is off none of this exists: no shader,
  no texture, no copy.
- **Outline placement.** *Draw the outline inside the cursor's edge*
  (`OutlineInside`, default off) turns the outline inwards: it replaces the
  cursor's outermost pixels instead of surrounding it, so the cursor keeps its
  size.
- **Fullscreen (opt-in).** With *Use the normal cursor while a fullscreen window
  is focused* (`NativeCursorInFullscreen`), KWin draws the cursor itself while the
  focused window is fullscreen, so the hardware cursor and direct scanout can be used.
- **Respects "no cursor".** When a client asks for no cursor (a VM viewer with
  absolute tablet input, a game), nothing is drawn, just as KWin itself would
  draw nothing, and direct scanout is allowed again.
- **Fail-closed.** If the cursor can't be drawn (a texture or shader is
  unavailable, or there is nothing drawable with the current settings), the
  real cursor is given back immediately instead of leaving the pointer
  invisible. Drawing is retried with exponential backoff (1 s up to 32 s),
  only from frames that happen anyway, and the real cursor is hidden again
  only after everything needed has been prepared, so a persistent problem
  never makes it flicker. GL errors during the draw itself are not detected.
- **Plays well with other cursor effects.** The effect steps aside while
  *Shake Cursor* or *Hide Cursor* owns the pointer, instead of inverting
  whatever those effects just drew. Those effects are looked up again from time
  to time, so it doesn't matter whether they load before or after this one.
- **Configurable.** Settings (invert threshold, whether translucent parts are
  drawn as themed) are available from the configure button of the Desktop
  Effects module and apply immediately; they live in `kwinrc` under the
  `[Effect-xorcursor]` group.
- **Direct scanout friendly when idle.** With a cursor being drawn, direct
  scanout is deliberately blocked (it would bypass the compositing passes and
  the real cursor is hidden); with no cursor image there is nothing to draw
  and scanout is allowed again.

## Build

```bash
cmake -B build -S . -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
sudo cmake --install build
```

## Tests

The tests need only Qt (and `glslangValidator` for the shader check). They run as part
of the normal build (`ctest`), during `nix build`, or on their own:

```sh
cmake -S tests -B build-tests && cmake --build build-tests
ctest --test-dir build-tests --output-on-failure
```

| Test | Checks |
| --- | --- |
| `tst_cursormask` | the inverted rects match the alpha threshold exactly and never overlap, also when scaled |
| `tst_settings` | the settings page matches `xorcursor.kcfg`; outline options depend on the outline |
| `tst_shadervalidation` | the outline shaders compile and link |
| `tst_shaderrender` | pixel results of the outline shaders; needs an OpenGL context, otherwise skipped |

They don't cover the parts that need a running KWin.

## Checking for KWin updates

KWin's effect API has no stability promise, so an update can break the build. Before
upgrading, run

```sh
./check-kwin-update.sh                                     # nixos-unstable-small
./check-kwin-update.sh github:NixOS/nixpkgs/nixos-unstable # or any other ref
```

It builds the effect and runs the tests against that nixpkgs' KWin without touching
`flake.lock`. Flakes only see files tracked by git, so `git add` new files first.
