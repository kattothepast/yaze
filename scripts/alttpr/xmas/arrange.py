"""Writes MIDI arrangements of public-domain Christmas carols.

usage: arrange.py OUT_DIR

Each carol is a melody written out by hand plus a chord per beat group; the
script adds a bass line and an accompaniment from the chords. The melodies
are traditional (all published before 1929); the arrangements are original.
General MIDI programs pick the ALTTP instruments (see midi_import.cc).
"""
import os
import struct
import sys

PPQ = 96  # MIDI ticks per quarter

NOTE_INDEX = {'C': 0, 'D': 2, 'E': 4, 'F': 5, 'G': 7, 'A': 9, 'B': 11}
LENGTHS = {'w': 4.0, 'h': 2.0, 'q': 1.0, 'e': 0.5, 's': 0.25, 't': 1 / 3}


def key_number(name):
    """'C4' -> 60, 'F#3' -> 54, 'Bb4' -> 70."""
    letter, rest = name[0], name[1:]
    n = NOTE_INDEX[letter]
    while rest and rest[0] in '#b':
        n += 1 if rest[0] == '#' else -1
        rest = rest[1:]
    return 12 * (int(rest) + 1) + n


def parse_line(text):
    """'E4q E4q E4h | rq G4e. A4s' -> [(keys or None, beats), ...]

    A token is NOTE[+NOTE...] then a length letter (w h q e s t), optionally
    dotted ('.'); 'r' is a rest. Bar lines are ignored.
    """
    out = []
    for tok in text.split():
        if tok == '|':
            continue
        dotted = tok.endswith('.')
        if dotted:
            tok = tok[:-1]
        length = LENGTHS[tok[-1]] * (1.5 if dotted else 1)
        body = tok[:-1]
        keys = None if body == 'r' else [key_number(k) for k in body.split('+')]
        out.append((keys, length))
    return out


CHORD_SHAPES = {
    '': [0, 4, 7], 'm': [0, 3, 7], '7': [0, 4, 7, 10], 'm7': [0, 3, 7, 10],
    'maj7': [0, 4, 7, 11], 'dim': [0, 3, 6], 'sus4': [0, 5, 7],
    '6': [0, 4, 7, 9], 'aug': [0, 4, 8],
}


def parse_chord(sym):
    """'F#m7' -> (root pitch class, intervals); 'C/G' -> bass G."""
    bass = None
    if '/' in sym:
        sym, b = sym.split('/')
        bass = NOTE_INDEX[b[0]] + (1 if b[1:2] == '#' else -1 if b[1:2] == 'b' else 0)
    root = NOTE_INDEX[sym[0]]
    rest = sym[1:]
    if rest[:1] in ('#', 'b'):
        root += 1 if rest[0] == '#' else -1
        rest = rest[1:]
    root %= 12
    return root, CHORD_SHAPES[rest], (bass % 12 if bass is not None else root)


def parse_chords(text):
    """'G:4 C:2 D7:2' -> [(chord, beats)]"""
    out = []
    for tok in text.split():
        if tok == '|':
            continue
        sym, beats = tok.split(':')
        out.append((sym, float(beats)))
    return out


def nearest(pc, around):
    """The key with pitch class pc closest to the key 'around'."""
    k = around - ((around - pc) % 12)
    return k + 12 if around - k > 6 else k


class Song:
    def __init__(self, title, bpm, beats_per_bar=4, beat_unit=4):
        self.title = title
        self.bpm = bpm
        self.beats_per_bar = beats_per_bar
        self.beat_unit = beat_unit
        self.parts = []  # (channel, program, volume, pan, notes)

    def part(self, channel, program, notes, volume=100, pan=64):
        self.parts.append((channel, program, volume, pan, notes))

    def write(self, path):
        tracks = []
        meta = bytearray()
        uspq = int(round(60e6 / self.bpm))
        meta += b'\x00\xff\x51\x03' + uspq.to_bytes(3, 'big')
        unit_pow = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4}[self.beat_unit]
        meta += b'\x00\xff\x58\x04' + bytes([self.beats_per_bar, unit_pow, 24, 8])
        meta += b'\x00\xff\x2f\x00'
        tracks.append(bytes(meta))
        for channel, program, volume, pan, notes in self.parts:
            events = []  # (tick, order, bytes)
            events.append((0, 0, bytes([0xC0 | channel, program])))
            events.append((0, 0, bytes([0xB0 | channel, 7, volume])))
            events.append((0, 0, bytes([0xB0 | channel, 10, pan])))
            for start, length, key, vel in notes:
                a = int(round(start * PPQ))
                b = int(round((start + length) * PPQ))
                events.append((a, 2, bytes([0x90 | channel, key, vel])))
                events.append((b, 1, bytes([0x80 | channel, key, 0])))
            events.sort(key=lambda e: (e[0], e[1]))
            data = bytearray()
            now = 0
            for tick, _, msg in events:
                data += varlen(tick - now) + msg
                now = tick
            data += b'\x00\xff\x2f\x00'
            tracks.append(bytes(data))
        with open(path, 'wb') as f:
            f.write(b'MThd' + struct.pack('>IHHH', 6, 1, len(tracks), PPQ))
            for t in tracks:
                f.write(b'MTrk' + struct.pack('>I', len(t)) + t)


def varlen(v):
    out = [v & 0x7F]
    v >>= 7
    while v:
        out.append(0x80 | (v & 0x7F))
        v >>= 7
    return bytes(reversed(out))


def line_notes(text, vel=96, start=0.0, legato=0.95):
    notes, t = [], start
    for keys, length in parse_line(text):
        if keys:
            for k in keys:
                notes.append((t, length * legato, k, vel))
        t += length
    return notes, t


def length_of(text):
    return sum(l for _, l in parse_line(text))


def bass_line(chords, around=43, pattern='root5', vel=90, beat=1.0):
    """A bass part: 'root5' plays root and fifth on alternate beats,
    'root' holds the root, 'walk' plays root-3rd-5th-3rd."""
    notes, t = [], 0.0
    for sym, beats in chords:
        root, shape, bass = parse_chord(sym)
        r = nearest(bass, around)
        fifth = nearest((root + 7) % 12, r + 5)
        third = nearest((root + shape[1]) % 12, r + 4)
        steps = max(1, int(round(beats / beat)))
        for i in range(steps):
            if pattern == 'root':
                if i == 0:
                    notes.append((t, beats * 0.9, r, vel))
                break
            if pattern == 'root5':
                k = r if i % 2 == 0 else fifth
            else:  # walk
                k = [r, third, fifth, third][i % 4]
            notes.append((t + i * beat, beat * 0.85, k, vel))
        t += beats
    return notes


def chord_part(chords, around=62, pattern='offbeat', vel=70, beat=1.0,
               voices=3):
    """Accompaniment: 'offbeat' hits on beats 2 and 4 (or the off-beats of
    3/4), 'block' holds the chord, 'arp' arpeggiates in eighths,
    'arp3' arpeggiates in triplet-feel eighths of 6/8."""
    notes, t = [], 0.0
    for sym, beats in chords:
        root, shape, _ = parse_chord(sym)
        keys = sorted(nearest((root + iv) % 12, around) for iv in shape)[:voices]
        if pattern == 'block':
            for k in keys:
                notes.append((t, beats * 0.92, k, vel))
        elif pattern == 'offbeat':
            steps = int(round(beats / beat))
            for i in range(steps):
                if i % 2 == 1 or steps == 1:
                    for k in keys:
                        notes.append((t + i * beat, beat * 0.6, k, vel))
        elif pattern in ('arp', 'arp3'):
            step = 0.5
            order = keys + [keys[0] + 12] + keys[1:][::-1]
            n = int(round(beats / step))
            for i in range(n):
                notes.append((t + i * step, step * 1.8, order[i % len(order)], vel))
        elif pattern == 'waltz':  # 3/4: rest on 1, chord on 2 and 3
            steps = int(round(beats / beat))
            for i in range(steps):
                if i % 3 != 0:
                    for k in keys:
                        notes.append((t + i * beat, beat * 0.6, k, vel))
        t += beats
    return notes


def chord_at(chords, t):
    pos = 0.0
    for sym, beats in chords:
        if pos <= t + 1e-6 < pos + beats:
            return sym
        pos += beats
    return chords[-1][0]


def harmony_below(melody, chords, vel_drop=25):
    """A second voice: for each melody note, the nearest tone of the chord
    under it at least a minor third lower."""
    out = []
    for t, l, k, v in melody:
        root, shape, _ = parse_chord(chord_at(chords, t))
        pcs = {(root + iv) % 12 for iv in shape}
        h = k - 3
        while h % 12 not in pcs:
            h -= 1
        out.append((t, l, h, max(1, v - vel_drop)))
    return out


def bells(length, every=0.5, key=54, vel=50, accent=None):
    """A light tambourine (sleigh bell) pulse on the drum channel."""
    notes, t = [], 0.0
    i = 0
    while t < length - 1e-6:
        v = vel + (18 if accent and i % accent == 0 else 0)
        notes.append((t, 0.1, key, v))
        t += every
        i += 1
    return notes


def backbeat(length, bar, key=42, vel=40):
    """A quiet closed hi-hat on beats 2 and 4."""
    notes, t = [], 0.0
    while t < length - 1e-6:
        for beat in range(1, bar, 2):
            if t + beat < length - 1e-6:
                notes.append((t + beat, 0.1, key, vel))
        t += bar
    return notes


def drums(length, bar, kick=36, snare=38, vel=70):
    notes, t = [], 0.0
    while t < length - 1e-6:
        notes.append((t, 0.1, kick, vel))
        if bar >= 4:
            notes.append((t + 1, 0.1, snare, vel - 15))
            notes.append((t + 2, 0.1, kick, vel - 10))
            notes.append((t + 3, 0.1, snare, vel - 15))
        t += bar
    return notes


def check(title, melody, chords):
    ml, cl = length_of(melody), sum(b for _, b in parse_chords(chords))
    if abs(ml - cl) > 1e-6:
        raise SystemExit(f'{title}: melody lasts {ml} beats, chords {cl}')
    return ml


# GM programs
PIANO, CELESTA, GLOCK, MUSIC_BOX, ORGAN, GUITAR, BASS = 0, 8, 9, 10, 19, 24, 33
STRINGS, PIZZ, HARP, CHOIR, TRUMPET, TROMBONE, HORN = 48, 45, 46, 52, 56, 57, 60
OBOE, CLARINET, FLUTE, PAD = 68, 71, 73, 89
DRUMS = 9  # channel


def jingle_bells():
    # Verse and chorus, G major. Pierpont, 1857.
    verse = (
        'D4q B4q A4q G4q | D4h. D4e D4e | D4q B4q A4q G4q | E4w | '
        'E4q C5q B4q A4q | F#4w | D5q D5q C5q A4q | B4w | '
        'D4q B4q A4q G4q | D4w | D4q B4q A4q G4q | E4h. E4q | '
        'E4q C5q B4q A4q | D5q D5q D5q D5q | E5q D5q C5q A4q | G4h D5h | ')
    chorus = (
        'B4q B4q B4h | B4q B4q B4h | B4q D5q G4q. A4e | B4w | '
        'C5q C5q C5q. C5e | C5q B4q B4q B4e B4e | B4q A4q A4q B4q | A4h D5h | '
        'B4q B4q B4h | B4q B4q B4h | B4q D5q G4q. A4e | B4w | '
        'C5q C5q C5q. C5e | C5q B4q B4q B4e B4e | D5q D5q C5q A4q | G4w | ')
    verse_chords = (
        'G:4 G:4 G:4 C:4 C:4 D:4 D7:4 G:4 '
        'G:4 G:4 G:4 C:4 C:4 G:4 D7:4 G:2 D7:2 ')
    chorus_chords = (
        'G:4 G:4 G:4 G:4 C:4 G:4 A7:4 D7:4 '
        'G:4 G:4 G:4 G:4 C:4 G:4 D7:4 G:4 ')
    melody = verse + chorus + chorus
    chords = verse_chords + chorus_chords + chorus_chords
    total = check('Jingle Bells', melody, chords)
    s = Song('Jingle Bells', 168)
    m, _ = line_notes(melody, vel=110, legato=0.85)
    s.part(0, FLUTE, m, volume=110)
    s.part(1, BASS, bass_line(parse_chords(chords), around=43), volume=110)
    s.part(2, PIZZ, chord_part(parse_chords(chords), around=64), volume=85,
           pan=40)
    s.part(DRUMS, 0, backbeat(total, 4), volume=70)
    return s


def deck_the_halls():
    # Welsh traditional (Nos Galan), F major.
    a = ('C5q. Bb4e A4q G4q | F4q G4q A4q F4q | G4e A4e Bb4e G4e A4q. G4e | '
         'F4q E4q F4h | ')
    b = ('G4q. A4e Bb4q G4q | A4q. Bb4e C5q G4q | A4e B4e C5q D5e E5e F5q | '
         'E5q D5q C5h | ')
    c = ('D5e D5e D5e D5e C5q. Bb4e | A4q G4q F4h | ')
    melody = a + a + b + 'C5q. Bb4e A4q G4q | F4q G4q A4q F4q | ' \
        'D5e D5e D5e D5e C5q. Bb4e | A4q G4q F4h | '
    chords_a = 'F:4 F:2 C7:2 Gm:2 F:2 F:1 C7:1 F:2 '
    chords = (chords_a + chords_a + 'C7:4 F:2 C:2 F:2 G7:2 C:4 '
              'F:4 F:2 C7:2 Bb:4 F:1 C7:1 F:2 ')
    total = check('Deck the Halls', melody, chords)
    s = Song('Deck the Halls', 132)
    m, _ = line_notes(melody, vel=105, legato=0.9)
    s.part(0, TRUMPET, m, volume=100)
    s.part(1, HORN, harmony_below(m, parse_chords(chords)), volume=80,
           pan=80)
    s.part(2, BASS, bass_line(parse_chords(chords), around=41), volume=110)
    s.part(3, HARP, chord_part(parse_chords(chords), around=60,
                               pattern='arp'), volume=70, pan=44)
    return s


def god_rest_ye():
    # English traditional, E minor.
    line1 = ('E4q | E4q B4q B4q A4q | G4q F#4q E4q D4q | E4q F#4q G4q A4q | '
             'B4h. ')
    line2 = ('E4q | E4q B4q B4q A4q | G4q F#4q E4q D4q | E4q F#4q G4q A4q | '
             'B4h. B4q | C5q A4q B4q C5q | D5q E5q B4q A4q | G4q E4q F#4q G4q | '
             'A4h G4q A4q | B4h C5q B4q | B4q A4q G4q F#4q | E4h G4e F#4e E4q | '
             'A4h G4q A4q | B4q C5q D5q E5q | B4q A4q G4q F#4q | E4h. ')
    # The pickup makes bars uneven; chords follow the melody's beats.
    melody = 'rh. ' + line1 + line2 + 'rq'
    chords = ('Em:3 Em:1 '
              'Em:4 C:2 B7:2 Em:2 Am:2 B:4 '
              'Em:4 C:2 B7:2 Em:2 Am:2 B:3 B7:1 '
              'Am:4 Em:2 Am:2 Em:2 D:2 Am:2 B7:2 '
              'Em:4 Am:2 B7:2 Em:4 Am:2 D:2 G:2 C:2 Am:2 B7:2 Em:4')
    total = check('God Rest Ye', melody, chords)
    s = Song('God Rest Ye Merry Gentlemen', 140)
    m, _ = line_notes(melody, vel=110, legato=0.9)
    s.part(0, STRINGS, m, volume=110)
    s.part(1, TROMBONE, bass_line(parse_chords(chords), around=40,
                                  pattern='root5'), volume=105)
    s.part(2, STRINGS, chord_part(parse_chords(chords), around=59,
                                  pattern='offbeat'), volume=80, pan=44)
    s.part(DRUMS, 0, drums(total, 4, vel=75), volume=90)
    return s


def silent_night():
    # Gruber, 1818. B-flat major, 6/8 (written here in eighths: q = 2
    # eighths, so one bar of 6/8 = 3 quarters of this notation).
    melody = (
        'F4q. G4e F4q | D4h. | F4q. G4e F4q | D4h. | '
        'C5h C5q | A4h. | Bb4h Bb4q | F4h. | '
        'G4h G4q | Bb4q. A4e G4q | F4q. G4e F4q | D4h. | '
        'G4h G4q | Bb4q. A4e G4q | F4q. G4e F4q | D4h. | '
        'C5h C5q | Eb5q. C5e A4q | Bb4h. | D5h. | '
        'Bb4q F4q D4q | F4q. Eb4e C4q | Bb3h. | Bb3h. | ')
    chords = ('Bb:3 Bb:3 Bb:3 Bb:3 F7:3 F7:3 Bb:3 Bb:3 '
              'Eb:3 Eb:3 Bb:3 Bb:3 Eb:3 Eb:3 Bb:3 Bb:3 '
              'F7:3 F7:3 Bb:3 Bb:3 Bb:3 F7:3 Bb:3 Bb:3')
    total = check('Silent Night', melody, chords)
    s = Song('Silent Night', 66, beats_per_bar=3, beat_unit=4)
    m, _ = line_notes(melody, vel=95, legato=0.97)
    s.part(0, FLUTE, m, volume=105)
    s.part(1, HARP, chord_part(parse_chords(chords), around=58,
                               pattern='arp'), volume=80, pan=48)
    s.part(2, STRINGS, bass_line(parse_chords(chords), around=46,
                                 pattern='root'), volume=85, pan=80)
    s.part(3, CHOIR, chord_part(parse_chords(chords), around=62,
                                pattern='block', voices=2), volume=55)
    return s


def carol_of_the_bells():
    # Leontovych, "Shchedryk" (published 1916). G minor, 3/4.
    motif = 'Bb4q A4e Bb4e G4q | '
    melody = motif * 4
    melody += motif * 4  # second voice enters (added below)
    melody += ('D5q C5e D5e Bb4q | ' * 2) + ('F5q Eb5e F5e D5q | ' * 2)
    melody += ('G5e G5e G5e F5e Eb5e D5e | C5e C5e C5e Bb4e A4e G4e | '
               'Bb4e Bb4e Bb4e A4e G4e F4e | A4q Bb4q G4q | ') * 2
    melody += motif * 4
    chords = ('Gm:3 ' * 8 + 'Gm:3 Gm:3 Bb:3 Bb:3 ' +
              'Eb:3 Cm:3 Bb:3 D7:2 Gm:1 ' * 2 + 'Gm:3 ' * 4)
    total = check('Carol of the Bells', melody, chords)
    s = Song('Carol of the Bells', 150, beats_per_bar=3)
    m, _ = line_notes(melody, vel=100, legato=0.8)
    s.part(0, CELESTA, m, volume=105)
    # A descending line under the motif from bar 5 on (G F Eb D per bar).
    lower = []
    t = 12.0
    for i in range(int((total - 12) // 3)):
        k = [67, 65, 63, 62][i % 4]
        lower.append((t, 2.8, k - 12, 80))
        t += 3
    s.part(1, STRINGS, lower, volume=90, pan=80)
    s.part(2, PIZZ, bass_line(parse_chords(chords), around=43, pattern='root'),
           volume=100)
    s.part(3, CHOIR, chord_part(parse_chords(chords), around=62,
                                pattern='block', voices=2), volume=50, pan=44)
    return s


def we_wish_you():
    # English traditional (West Country). G major, 3/4.
    melody = (
        'rh D4q | G4q G4e A4e G4e F#4e | E4q E4q E4q | A4q A4e B4e A4e G4e | '
        'F#4q D4q D4q | B4q B4e C5e B4e A4e | G4q E4q D4e D4e | '
        'E4q A4q F#4q | G4h D4q | '
        'G4q G4q G4q | F#4h F#4q | G4q F#4q E4q | D4h A4q | '
        'B4q A4q G4q | D5q D4q D4e D4e | E4q A4q F#4q | G4h rq | ')
    chords = ('G:2 D7:1 '
              'G:3 C:3 A7:3 D:3 B7:3 Em:3 C:1 D7:2 G:3 '
              'G:3 D:3 A7:3 D:3 G:3 D7:3 C:1 D7:2 G:3')
    total = check('We Wish You a Merry Christmas', melody, chords)
    s = Song('We Wish You a Merry Christmas', 160, beats_per_bar=3)
    m, _ = line_notes(melody, vel=105, legato=0.85)
    s.part(0, FLUTE, m, volume=105)
    s.part(1, PIZZ, chord_part(parse_chords(chords), around=62,
                               pattern='waltz'), volume=75, pan=44)
    s.part(2, BASS, bass_line(parse_chords(chords), around=43,
                              pattern='root'), volume=105)
    return s


def joy_to_the_world():
    # Tune "Antioch" (Mason after Handel, 1839). D major.
    melody = (
        'D5h C#5q. B4e | A4h. G4q | F#4h E4h | D4h. A4q | '
        'B4h. B4q | C#5h. C#5q | D5h. D5q | '
        'D5q C#5q B4q A4q | A4q. G4e F#4q D5q | '
        'D5q C#5q B4q A4q | A4q. G4e F#4q F#4q | '
        'F#4q F#4q F#4q F#4e G4e | A4h. G4e F#4e | '
        'E4q E4q E4q E4e F#4e | G4h. F#4e E4e | '
        'D4q D5h B4q | A4q. G4e F#4q G4q | F#4h E4h | D4w | ')
    chords = ('D:4 D:3 G:1 D:2 A7:2 D:4 '
              'G:4 A:4 D:4 '
              'D:4 A7:2 D:2 D:4 A7:2 D:2 '
              'D:4 D:4 A7:4 A7:4 '
              'D:1 G:3 A7:2 D:1 A7:1 D:2 A7:2 D:4')
    total = check('Joy to the World', melody, chords)
    s = Song('Joy to the World', 112)
    m, _ = line_notes(melody, vel=110, legato=0.9)
    s.part(0, TRUMPET, m, volume=105)
    s.part(1, HORN, harmony_below(m, parse_chords(chords)), volume=80,
           pan=80)
    s.part(2, STRINGS, chord_part(parse_chords(chords), around=62,
                                  pattern='block'), volume=60, pan=44)
    s.part(3, BASS, bass_line(parse_chords(chords), around=40,
                              pattern='root5'), volume=105)
    s.part(DRUMS, 0, drums(total, 4, vel=70), volume=85)
    return s


def good_king_wenceslas():
    # Tune "Tempus adest floridum" (Piae Cantiones, 1582). G major.
    line = 'G4q G4q G4q A4q | G4q G4q D4h | E4q D4q E4q F#4q | G4h G4h | '
    melody = (line + line +
              'D5q C5q B4q A4q | B4q A4q G4h | E4q D4q E4q F#4q | G4h G4h | '
              'D4q D4q E4q F#4q | G4q G4q A4h | D5q C5q B4q A4q | '
              'G4h C5h | G4w | ')
    line_chords = 'G:4 G:2 D:2 Em:2 D7:2 G:4 '
    chords = (line_chords * 2 + 'G:2 D7:2 G:1 D:1 G:2 Em:2 D7:2 G:4 '
              'D:4 G:2 D:2 G:2 D7:2 G:2 C:2 G:4')
    total = check('Good King Wenceslas', melody, chords)
    s = Song('Good King Wenceslas', 120)
    m, _ = line_notes(melody, vel=105, legato=0.85)
    s.part(0, HORN, m, volume=105)
    s.part(1, STRINGS, harmony_below(m, parse_chords(chords)), volume=75,
           pan=80)
    s.part(2, BASS, bass_line(parse_chords(chords), around=43,
                              pattern='root5'), volume=105)
    s.part(3, PIZZ, chord_part(parse_chords(chords), around=60,
                               pattern='offbeat'), volume=65, pan=44)
    s.part(DRUMS, 0, drums(total, 4, vel=65), volume=80)
    return s


def what_child_is_this():
    # Tune "Greensleeves" (16th century). A minor, 3/4.
    half = ('C5h D5q | E5q. F5e E5q | D5h B4q | G4q. A4e B4q | ')
    melody = ('rh A4q | ' + half +
              'C5h A4q | A4q. G#4e A4q | B4h G#4q | E4h A4q | ' + half +
              'C5q. B4e A4q | G#4q. F#4e G#4q | A4h. | A4h. | '
              'G5h. | G5q. F#5e E5q | D5h B4q | G4q. A4e B4q | '
              'C5h A4q | A4q. G#4e A4q | B4h G#4q | E4h. | '
              'G5h. | G5q. F#5e E5q | D5h B4q | G4q. A4e B4q | '
              'C5q. B4e A4q | G#4q. F#4e G#4q | A4h. | A4h. | ')
    chords = ('Am:3 '
              'Am:3 C:3 G:3 Em:3 Am:3 E:3 E:3 E:3 '
              'Am:3 C:3 G:3 Em:3 Am:3 E:3 Am:3 Am:3 '
              'C:3 C:3 G:3 Em:3 Am:3 E:3 E:3 E:3 '
              'C:3 C:3 G:3 Em:3 Am:3 E:3 Am:3 Am:3')
    total = check('What Child Is This', melody, chords)
    s = Song('What Child Is This', 110, beats_per_bar=3)
    m, _ = line_notes(melody, vel=100, legato=0.9)
    s.part(0, OBOE, m, volume=105)
    s.part(1, HARP, chord_part(parse_chords(chords), around=57,
                               pattern='arp'), volume=75, pan=48)
    s.part(2, STRINGS, bass_line(parse_chords(chords), around=45,
                                 pattern='root'), volume=90, pan=80)
    s.part(3, CHOIR, chord_part(parse_chords(chords), around=64,
                                pattern='block', voices=2), volume=45)
    return s


CAROLS = {
    'jingle_bells': jingle_bells,
    'deck_the_halls': deck_the_halls,
    'god_rest_ye': god_rest_ye,
    'silent_night': silent_night,
    'carol_of_the_bells': carol_of_the_bells,
    'we_wish_you': we_wish_you,
    'joy_to_the_world': joy_to_the_world,
    'good_king_wenceslas': good_king_wenceslas,
    'what_child_is_this': what_child_is_this,
}


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, make in CAROLS.items():
        song = make()
        song.write(os.path.join(out, name + '.mid'))
        print(f'{name}.mid  {song.title}')


if __name__ == '__main__':
    main()
