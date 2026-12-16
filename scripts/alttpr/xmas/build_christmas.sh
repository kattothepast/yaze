#!/usr/bin/env bash
# Builds the Christmas music patch for the ALTTPR base.
#
# usage: build_christmas.sh BASE.sfc OUT_DIR [OVERWORLD_MIDI_DIR]
#
# The carols go to the dungeon songs. Overworld songs come from MIDI files
# you supply in OVERWORLD_MIDI_DIR, by name:
#   light_world.mid  dark_world.mid  kakariko.mid  lost_woods.mid
# A missing file leaves that song as it is in the base.
#
# Set Z3ED to the z3ed binary if it is not on PATH (or beside this script
# in linux-x86_64/).
set -euo pipefail

base=$1
mkdir -p "$2"
out=$(cd "$2" && pwd)
overworld=${3:+$(cd "$3" && pwd)}
here=$(cd "$(dirname "$0")" && pwd)
z3ed=${Z3ED:-$(command -v z3ed || echo "$here/linux-x86_64/z3ed")}

mkdir -p "$out/midi"
python3 "$here/arrange.py" "$out/midi" >/dev/null
cp "$base" "$out/base.sfc"

songs=(
  --song "14=$out/midi/we_wish_you.mid"          # shops
  --song "16=$out/midi/joy_to_the_world.mid"     # Hyrule Castle
  --song "17=$out/midi/jingle_bells.mid"         # Pendant dungeons
  --song "18=$out/midi/deck_the_halls.mid"       # caves
  --song "20=$out/midi/silent_night.mid"         # Sanctuary
  --song "21=$out/midi/carol_of_the_bells.mid"   # bosses
  --song "22=$out/midi/god_rest_ye.mid"          # Crystal dungeons
  --song "27=$out/midi/what_child_is_this.mid"   # fairy fountains
  --song "28=$out/midi/good_king_wenceslas.mid"  # song 28 ("Pyramid")
)
if [[ -n "$overworld" ]]; then
  for pair in 2:light_world 9:dark_world 7:kakariko 5:lost_woods; do
    file="$overworld/${pair#*:}.mid"
    if [[ -f "$file" ]]; then
      songs+=(--song "${pair%%:*}=$file")
    fi
  done
fi

cd "$out"
"$z3ed" alttpr-music --base base.sfc --out christmas.asm --futaba-project \
  --preview-dir previews "${songs[@]}"
