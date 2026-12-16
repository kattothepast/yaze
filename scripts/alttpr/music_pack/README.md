# Replacing all of the ALTTPR base's music

`z3ed alttpr-music-pack` rebuilds the base's music from tracker modules (MOD,
S3M, XM, IT) and MIDI files. Modules bring their own samples. The music moves
to banks the base leaves empty, so songs no longer have to fit where the
originals were. The result is a Futaba patch.

```bash
z3ed alttpr-music-pack --base base.sfc --out music.asm --futaba-project \
  --songs-file songs.txt --silence-unreplaced --preview-dir previews
futaba build music.futaba
```

`songs.txt` names a file per song number (see `example_songs.txt`):

```
2  = light_world.xm     # paths are relative to this list
9  = dark_world.it
16 = castle.mod
```

`--song 2=light_world.xm` does the same on the command line. One file given
for several numbers is stored once per bank.

## What the patch changes

- **SPC loaders.** The four loaders now point at new upload chains: boot,
  overworld, dungeon and credits. The chains go in banks $3C-$3E, $34-$35 and
  $38 (`--music-banks` to change). The generator never writes to these banks.
- **Echo off.** The engine always writes a zero echo delay, which frees the
  4 KB echo buffer (`--keep-echo` keeps it).
- **Sample directory and instrument table.** The directory grows to 101
  entries. The instrument table moves to $3EE2 with 64 slots, and two engine
  bytes are patched to match.
- **Sound effects and their samples are kept.** Their samples are repacked
  after the instrument table.

Each bank (overworld 1-15, dungeon 16-31, credits 32-34) has about 28.5 KB
for its songs and their samples. A bank that does not fit has its samples
resampled lower until it does, and the report says by how much. If even
2 kHz samples do not fit, the command stops and gives the sizes.

Songs not given keep their vanilla music (re-encoded, with the same notes),
unless `--silence-unreplaced` is used. Songs that share data in the base
follow the song they share it with: song 15 (the randomizer's dark woods
copy of 13) plays a replaced 13, and song 24 plays a replaced 18.

## Converting modules

- Up to 8 channels play. A module with more has its notes packed into 8 song
  channels: a channel's note goes to a free one. Notes that find none are
  dropped and counted in the report.
- Converted: notes, instruments, volume, panning, volume slides (as fades),
  portamento (as pitch slides), vibrato, arpeggio, tempo and speed, pattern
  breaks, jumps and loops. Effects that are not converted are listed with how
  often they occur, e.g. sample offset (O).
- Each module pattern becomes a song pattern, and a song loops back to the
  start of one. A note held across a pattern break joins the two patterns
  (`--restrike` instead restarts the note at the break, which keeps patterns
  separate and smaller).
- Repeated runs of notes are stored once, as subroutines, which usually
  halves a song's size. `--no-compress` turns this off for comparison.
- `--max-seconds 90` stops a long module at the first pattern past 90 s, and
  the song loops from there.
- XM/IT volume envelopes become the DSP's ADSR (approximately). Ping-pong
  loops are unrolled; one-shot samples are cut where the song stops playing
  them.
- `--vanilla-instruments` maps each sample to an ALTTP instrument by its
  name instead of using the module's samples. Use
  `--map <song>:<sample>=<instrument>` to choose them by hand.
- `z3ed alttpr-music-pack --info file.xm` lists a module's samples.

## Checking

`--preview-dir` writes a WAV per replaced song, rendered from the patched
ROM. `--render <n>` renders songs of any ROM, such as the Futaba build:

```bash
z3ed alttpr-music-pack --base music.sfc --render 2 --render 16 --preview-dir check
```

## Limits

- A tracker module is often far larger than an SNES song: vanilla songs take
  about 1 KB each, and a busy 4-channel MOD 3-8 KB after compression. Expect
  to shorten modules (`--max-seconds`), share files between songs, or keep
  some vanilla songs to fill a whole bank.
- MSU-1 still works: a pack that has a track replaces the SPC song for it.
- The generator's music-off option writes zero volumes into the original
  song data, which the patch no longer uses, so music-off has no effect.
  Muting through MSU still does.
- Modules that use more than 64 instruments in one bank, or more than about
  100 samples, are refused.
