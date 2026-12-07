# Generates src/zelda3/alttpr/alttpr_us_view_table.inc: runs of US-layout PC
# offsets and the JP 1.0 PC offsets their bytes come from.
import json, sys
sp = json.load(open(sys.argv[1]))
def s2p(s): return ((s >> 16) & 0x7f) * 0x8000 + (s & 0x7fff)
EXCLUDE_PC = [(0x58000, 0x68000),   # banks 0B/0C: terrain streams (pointer-referenced)
              (0xC8000, 0xDB1D7)]   # SPC upload chains (same PC in US and JP)
EXPLICIT = [(0x1B400, 0x1B3C0, 0x33C0, 'Map32 top-right'),
            (0x23400, 0x233C0, 0x33C0, 'Map32 bottom-right')]
mapping = {}
for us_s, us_e, delta, label, n, chk, bad in sp:
    if chk and bad * 4 > chk and abs(delta) > 0x400:
        continue
    for s in range(us_s, us_e):
        j = s + delta
        if (s & 0xFFFF) < 0x8000 or (j & 0xFFFF) < 0x8000 or (j >> 16) >= 0x40:
            continue
        us = s2p(s)
        if any(a <= us < b for a, b in EXCLUDE_PC):
            continue
        mapping[us] = s2p(j)
for us, jp, n, _ in EXPLICIT:
    for k in range(n):
        mapping[us + k] = jp + k
runs = []
for us in sorted(mapping):
    jp = mapping[us]
    if us == jp:
        continue  # identity needs no entry
    if runs and runs[-1][0] + runs[-1][2] == us and runs[-1][1] + runs[-1][2] == jp:
        runs[-1][2] += 1
    else:
        runs.append([us, jp, 1])
with open(sys.argv[2], 'w') as f:
    f.write('// Generated from the shared labels of the usdasm and jpdasm\n')
    f.write('// disassemblies (scripts/alttpr/gen_view_table.py). Each entry copies\n')
    f.write('// {length} bytes from JP 1.0 PC {jp} to US PC {us}; every other\n')
    f.write('// byte keeps its JP position. No ROM data is included.\n')
    for us, jp, n in runs:
        f.write('{0x%06X, 0x%06X, 0x%X},\n' % (us, jp, n))
print('runs', len(runs), 'bytes', sum(r[2] for r in runs))
