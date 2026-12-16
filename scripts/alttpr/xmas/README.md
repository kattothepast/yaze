# Christmas music for the ALTTPR base

`arrange.py` writes MIDI arrangements of public-domain carols. `z3ed
alttpr-music` turns MIDI files into songs in the base ROM and writes a Futaba
patch that changes only the music.

## Build the patch

```bash
scripts/alttpr/xmas/build_christmas.sh base.sfc out [overworld_midi_dir]
```

The carols go to the dungeon songs:

| Song | Plays in | Carol |
|---|---|---|
| 14 | shops | We Wish You a Merry Christmas |
| 16 | Hyrule Castle | Joy to the World |
| 17 | Pendant dungeons | Jingle Bells |
| 18 | caves | Deck the Halls |
| 20 | Sanctuary | Silent Night |
| 21 | bosses | Carol of the Bells |
| 22 | Crystal dungeons | God Rest Ye Merry Gentlemen |
| 27 | fairy fountains | What Child Is This |
| 28 | "Pyramid" | Good King Wenceslas |

The overworld songs come from MIDI files in `overworld_midi_dir`, by name:
`light_world.mid` (song 2), `dark_world.mid` (9), `kakariko.mid` (7) and
`lost_woods.mid` (5). A missing file leaves the base's song. The script runs
`arrange.py`, then `z3ed alttpr-music` with these mappings; any song can also
be given by hand:

```bash
z3ed alttpr-music --base base.sfc --out christmas.asm --futaba-project \
  --preview-dir previews --song 2=light_world.mid --song 20=silent_night.mid
```

`christmas.asm` holds `org`/`db` lines for the music upload areas only. Build
it with Futaba (`futaba build christmas.futaba`), or include it from the
base's own build after the base's code.

The previews are WAV files rendered by the SPC emulator from the edited ROM.
`--render <song>` renders songs of any ROM as it is, such as the assembled
build, to check it:

```bash
z3ed alttpr-music --base christmas.sfc --render 2 --render 20 --preview-dir check
```

`z3ed alttpr-music --base base.sfc --list-songs` lists the song numbers.

## Limits

- Songs 13 (Death Mountain) and 15 (dark woods) are refused: the randomizer
  points song 15 at song 13's data.
- Song 11 (file select) stays resident in the sound driver and holds only
  about 500 bytes.
- A bank must hold its songs. The dungeon bank (16-31) holds the nine carols
  above with a little room to spare; the overworld bank (1-15) has room for
  four dense songs (a 64-bar, 8-channel song takes about 1.5 KB). Phrases that come
  back are stored once, so a song with repeats costs less.
- The seed generator's music-off option writes zero volumes at fixed
  addresses in the original songs. With replaced songs those writes can land
  in the new data. Leave music on with this patch.
- An MSU-1 pack replaces SPC music, so the patch is heard only without one.

## Writing MIDI for it

- At most 8 channels play at once. A MIDI channel with chords takes one song
  channel per note of the chord; the parts with the fewest notes are dropped
  first.
- Notes are placed on a grid of 3 N-SPC ticks (1/24 of a quarter).
- The sustain pedal is ignored: a piano part that relies on it plays its
  notes as written (often short).
- The General MIDI program picks the ALTTP instrument: piano 0-7, chimes
  8-15, ocarina 16-23 and 64-71, harp 24-31 and 45-46, strings 32-39 and
  48-51, choir 52-55, trumpet 56, trombone 57, horn 60, flute 72-79, square
  80-87. Channel 10 is drums.
- A note that runs a little past a bar line stops at it; a song's patterns
  start on bar lines.
