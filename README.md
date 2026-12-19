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
  KWin draws them exactly as the application made them. Theme cursors are still
  inverted. Default: on.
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

## Diagnostics

If the cursor misbehaves (for example over a VM viewer), enable the opt-in trace:

```sh
kwriteconfig6 --file kwinrc --group Effect-xorcursor --key Trace true
qdbus6 org.kde.KWin /Effects unloadEffect xorcursor
qdbus6 org.kde.KWin /Effects loadEffect xorcursor
tail -f "$XDG_RUNTIME_DIR/xorcursor-trace.log"
```

Output goes to that file (tmpfs, removed at logout) and to the journal. Every load writes
one line saying which build is loaded and what `Trace` was read as, even with tracing
off. With tracing on it logs what KWin reports about the cursor (source type, blank,
sizes, hotspot) and what the effect decides, only when something changes. Set `Trace`
to `false` to stop.
