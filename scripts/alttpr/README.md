# ALTTPR base tables

Generators for the tables in `src/zelda3/alttpr/`. Neither table contains
ROM data, only addresses and positions.

- `gen_view_table.py spans.json alttpr_us_view_table.inc` writes the runs that
  build the US-layout view of a JP 1.0 ROM. `spans.json` is a list of
  `[us_start, us_end, delta, label, label_count, checked, mismatched]` SNES
  spans, made by pairing the labels the US and JP disassemblies share and
  checking the US disassembly's inline data against a JP 1.0 ROM.
- `gen_stamps.py base.sfc base.sym > alttpr_stamps.inc` lists the overworld
  tiles the base stamps at runtime (bonk trees, inverted-mode edits). Re-run it
  against a fresh build of the base and its symbol file when those files
  change in the randomizer.
