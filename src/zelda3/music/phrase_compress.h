#ifndef YAZE_ZELDA3_MUSIC_PHRASE_COMPRESS_H
#define YAZE_ZELDA3_MUSIC_PHRASE_COMPRESS_H

#include <cstdint>

#include "zelda3/music/song_data.h"

namespace yaze::zelda3::music {

struct PhraseCompressReport {
  int subroutines = 0;
  int calls = 0;
  // Estimated bytes saved (before track sharing, which comes on top).
  int saved_bytes = 0;
};

/// Moves runs of notes and commands that a song repeats into subroutines
/// (command $EF), so each run is stored once: a run repeated back to back
/// becomes one call with a count. For songs built with tick positions
/// (imported from MIDI or tracker modules) whose tracks have no calls yet;
/// the song plays the same. Subroutines get the keys @p first_key upward in
/// song.subroutines (their addresses are assigned when the song is written).
PhraseCompressReport CompressRepeatedPhrases(MusicSong& song,
                                             uint16_t first_key = 0x0100);

}  // namespace yaze::zelda3::music

#endif  // YAZE_ZELDA3_MUSIC_PHRASE_COMPRESS_H
