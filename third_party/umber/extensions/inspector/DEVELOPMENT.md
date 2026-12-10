# The inspector

An overlay extension: a frame's record drawn over the frame itself, so a person or an agent can see
where a frame's cost went on the frame. It is built against umber's public API alone
(`include/umber.h`, [Overlays](../../DEVELOPMENT.md#overlays)) and works in any application drawing
with umber.

```c
umber_recording(g, UMBER_RECORD_ELEMENTS | UMBER_RECORD_PASSES);
umber_inspector *ins = umber_inspector_open(g, MONO_FAMILY, density);
umber_overlay(g, umber_inspector_draw, ins);
/* ... frames ... */
char json[1 << 20];
umber_inspector_json(ins, json, sizeof json);   /* what it drew over the last frame */
umber_overlay(g, NULL, NULL);
umber_inspector_close(ins);
```

It builds with umber's core: `inspector.c`, with `umber/include` on the include path.

## What it shows

Each part shows or not (`umber_inspector_show`):

| Part | What | From |
| --- | --- | --- |
| `boxes` | each element's box, its commands' boxes cut to their clips together, outlined, and its tag on a tab at its top left corner, with the application's name for it (`umber_inspector_names`) where the box is wide enough | this frame's element rows |
| `heat` | each element's box tinted by its cost, the largest boxes first, and a legend up to the frame's highest cost in milliseconds | CPU: this frame's time taking its commands in; GPU: the finished frame's passes of its own, and its share of the main passes by the pixels it covers |
| `lenses` | each lens command's box, its backdrop's region, `glass` or why it fell back, and `soft <N>px` when `rim_softness > 0` | this frame's lens rows |
| `totals` | CPU in all and by span, GPU in all and by pass, commands, instances, draws, pass breaks, lenses drawn and fallen back, bytes uploaded, glyphs, the atlas's misses and evictions, device memory, and the overlay's own cost | the finished frame's record |
| `events` | what the backend recovered from since it opened, each lens that fell back and why, and the application's marks (`umber_inspector_marks`), outlined, those saying the same once with how many | the finished frame's record, this frame's lens rows, the marks |

Element 0 is no element: it is neither outlined nor labelled. Boxes and CPU times are this frame's;
GPU times and totals are the finished frame's, which the totals' first line names ("frame N, costs
of frame M"), since a frame's GPU times come only once the GPU has run it. The GPU share of the main
passes is an apportioning by pixels covered, as fill-bound work splits; a lens's own passes are
measured.

`umber_inspector_json` gives what it drew over the last frame as one line of JSON: the frame and
the finished frame, the parts and the heat's measure and highest value, each element's box, label,
whether the label fitted, CPU time, GPU time of its own and share, and heat, each lens row
(including `rim_softness`), the marks, and the totals as it labelled them.

## Its look

It reads over any frame, light or dark. Text and the totals stand on panels of dark ink at 87%
opacity with a light hairline edge, in light grey, with figures brighter than their names. Every
stroke has a dark halo a unit wide either side of it, so a magenta element outline, a cyan glass lens
or an amber fallback shows against white as against black. Everything lies on whole device pixels: a
unit is the scale rounded, at least one pixel, the text 11 pixels at scale 1 in the face the
application gives, a monospace one, so columns line up. The totals stand at the frame's top right.

The one loud colour is the element's magenta. A tag is ink on a magenta tab, its text 9 pixels at
scale 1, set on the box's top left corner outside the box, on its top edge, where there is room
above, and just inside the corner otherwise, so it covers as little of what the element shows as
it can. Tabs are placed the costliest element first, the larger box first among equals; a tab that
would lie over one already placed, or past the frame, is left out, so where boxes nest densely
only the costly ones are named, and `labelled` in the JSON says which.

The heat runs thermal, from deep red through orange to yellow, and its opacity grows with the cube
of the cost's share of the frame's highest: an element below a quarter of the highest is not tinted,
one at half is tinted at 10%, the highest at 82%, so the cheap read as almost nothing and the costly
stand out. Nested boxes' tints lie over each other.
The legend shows the tint as the frame does, over a light ground, from nothing at its left to the
highest cost at its right.
