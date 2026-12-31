# Customizing the desktop

If you want more room for album covers, drag a divider. If a column
keeps disappearing when you narrow the window, open **View > Column
options...**. Choose the table, then set the column's minimum width
and which columns give way first.

## Layouts

Use **View > Customize tabs...** to choose your tabs and **View > Panel
order...** to arrange the Library panels. The keyboard follows the visible
panels in that order unless you've set a separate order in **Settings >
Keybindings...**. **View > Playlist metadata display...** lets you put a
comment or a date under each playlist name.

To try a different starting point, quit the desktop and launch it with
one of these presets.

- `muzaiten gui --preset classic` opens Library with artists on the left,
  albums and songs in the middle and the queue on the right.
- `muzaiten gui --preset queue-focus` gives the queue the main panel.
- `muzaiten gui --preset compact` hides the sidebars and puts playback
  controls along the bottom.

The window remembers adjustments between sessions. Choose **View > Save
layout to config...** to keep an editable `.layout` file in the
[configuration directory](data-safety.md#storage), under `layouts/`.
Use **View > Reset layout to base** to discard adjustments to the layout.

To make a variation, copy the saved file and open the copy with
`muzaiten gui --layout /path/to/my.layout`. Keep two spaces of indentation
per level. For example, on the `tab files` line set `layout=covers` to
start with folder artwork. Editing the file takes precedence over
adjustments saved against its earlier contents.

In a narrow window the menu bar becomes one **Menu** button, the tabs show
only their icons and the right sidebar steps aside. All of them return when
the window is wide enough. Your layout is not changed.

## Skins

Choose **Settings > Theme: Light**, **Theme: Dark** or **Theme: System
(Follow OS)**. For a different palette choose **Settings > Skin...**.
Use **View > Save skin to config...** to save a `.skin` file under `skins/`.

In a copy of the file, find the `[dark]` section. Try these values for
the selected row and progress bar, then pick the copy in **Settings > Skin...**.

```text
[dark]
row selected #2a4468
seek fill #3584e4
```

## Studio

Development builds with `MUZAITEN_UMBER_DEV_TOOLS=ON` include **Settings >
Toggle Studio** (**F12**). Release packages omit these tools. Pick an
element to inspect it, compare colors in **Theme**, or test a narrow
window in **Layout**.

**F9** lets you pin a note to a control. Press it again to hide the pins.
Captures can include song titles, artwork and other details on screen.
Check them before sharing. See [desktop diagnostics](internals/diagnostics.md)
for image and scene captures.
