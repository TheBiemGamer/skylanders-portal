# Figures

How figure files, the built-in catalog and the F6 figure picker work. See
[portal-protocol.md](portal-protocol.md) for how a figure's bytes reach the game.

## File format

- **`src/portal/figure_file.h/.cpp`** reads and writes a figure as a flat 1024-byte file
  (`LoadFigureFile`, and `SaveFigureFileAtomic`, which writes to a temporary file and renames it,
  so a crash mid-save can't corrupt the original).
- `CreateBlankFigure(id, variant)` builds a valid, blank figure from scratch: manufacturer and serial
  bytes, the id and variant at their fixed offsets (`0x10`, `0x1C`), a CRC-16/CCITT checksum, and
  the Mifare Classic sector-trailer access bits every sector needs for the game to treat the tag as
  valid. No dump of an existing figure is needed to create a new one.
- Every figure a slot holds (loaded at startup with `portal_figure`, placed from the overlay, or
  newly created) saves the game's writes back to the file it came from, through `SoftwarePortal`'s
  write callback in `src/portal_rex/portal_rex.cpp`.

## Catalog

`src/portal/figure_catalog.h/.cpp`:

- `AllSkylanders()` is the built-in id/variant to name/game table, so the picker shows names
  instead of raw ids.
- `ScanFigureCatalog(root)` finds `.dump` files under a folder, including subfolders, grouped by
  top-level subfolder.

## Overlay

`src/portal_rex/portal_overlay_dialog.cpp` is a `rex::ui::ImGuiDialog` that **F6** opens. The game
binds the key by calling `skylanders::RegisterPortalOverlay` from its `OnCreateDialogs`.

- **Browse** lists the figures `ScanFigureCatalog` finds, with a filter, and places or removes one
  in a chosen slot (0-15). A slot whose figure has backups shows "Backups of <file>", with Restore.
- **New Figure** creates a figure for a Skylander from `AllSkylanders()` and places it, through
  `CreateAndPlaceFigure`.
- In `usb` mode it lists the figures on the real portal, with their level, gold and XP, and a
  **Dump to file** button. In `hybrid` mode it only says whether a real portal is connected: its
  figures appear in the virtual portal as copies.

The overlay calls only the control API in `portal_rex/portal_rex.h` and `portal/figure_catalog.h`.
It never builds protocol frames.
