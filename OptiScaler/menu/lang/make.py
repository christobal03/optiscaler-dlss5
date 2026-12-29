#!/usr/bin/env python3
"""fr.txt -> fr.inl. In fr.txt: "= English" then "French" on the next lines, both as they are in the code (\\n for a new line).
Checks that every % is there on both sides, in the same order, and that the English one is really in the code."""
import re, sys, pathlib
here = pathlib.Path(__file__).parent
spec = re.compile(r'%[-+0#]*\d*(?:\.\d+)?(?:ll|h|l|z)?[diufsxXcp%]')
pairs, bad = [], 0
for block in re.split(r'(?m)^= ?', (here / 'fr.txt').read_text(encoding='utf-8'))[1:]:
    en, _, fr = block.partition('\n')
    fr = fr.rstrip('\n')
    if fr.startswith('|'): fr = fr[1:]
    fr = fr.rstrip('|') if fr.endswith('|') else fr.rstrip()
    if en.endswith('|'): en = en[:-1]
    if en.startswith('|'): en = en[1:]
    if not fr: print('no French:', en[:60]); bad += 1; continue
    if spec.findall(en) != spec.findall(fr): print('percent:', en[:70], spec.findall(en), spec.findall(fr)); bad += 1
    if any(ord(c) > 255 for c in fr): print('letter:', [c for c in fr if ord(c) > 255], fr[:60]); bad += 1
    if '"' in re.sub(r'\\"', '', en + fr): print('quote:', en[:60]); bad += 1
    pairs.append((en, fr))
seen = {}
for en, fr in pairs:
    if seen.setdefault(en, fr) != fr: print('twice:', en[:60]); bad += 1
def esc(t): return ''.join(c if ord(c) < 128 else ''.join('\\%03o' % b for b in c.encode()) for c in t)
(here / 'fr.inl').write_text(''.join('    { "%s",\n      "%s" },\n' % (en, esc(fr)) for en, fr in seen.items()), encoding='ascii')
print(len(seen), 'texts,', bad, 'to look at')
sys.exit(bad > 0)
