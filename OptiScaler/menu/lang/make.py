#!/usr/bin/env python3
"""xx.txt -> xx.inl, for every language. In xx.txt: "= English" then the other text on the next lines, both as they are in the code
(\\n for a new line). Checks that every % is there on both sides, in the same order, and that nothing leaves Latin-1, the letters the
menu's font is loaded with. A text that is missing stays in English in the menu."""
import re, sys, pathlib
here = pathlib.Path(__file__).parent
spec = re.compile(r'%[-+0#]*\d*(?:\.\d+)?(?:ll|h|l|z)?[diufsxXcp%]')
def esc(t): return ''.join(c if ord(c) < 128 else ''.join('\\%03o' % b for b in c.encode()) for c in t)
def make(lang):
    seen, bad = {}, 0
    def say(what, *more):
        nonlocal bad
        bad += 1
        print(lang, what, *more)
    for block in re.split(r'(?m)^= ?', (here / (lang + '.txt')).read_text(encoding='utf-8'))[1:]:
        en, _, other = block.partition('\n')
        other = other.rstrip('\n')
        if other.startswith('|'): other = other[1:]
        other = other[:-1] if other.endswith('|') else other.rstrip()
        if en.endswith('|'): en = en[:-1]
        if en.startswith('|'): en = en[1:]
        if not other: say('empty:', en[:60]); continue
        if spec.findall(en) != spec.findall(other): say('percent:', en[:70], spec.findall(en), spec.findall(other))
        if any(ord(c) > 255 for c in other): say('letter:', [c for c in other if ord(c) > 255], other[:60])
        if '"' in re.sub(r'\\"', '', en + other): say('quote:', en[:60])
        if (en[:1] == ' ') != (other[:1] == ' ') or (en[-1:] == ' ') != (other[-1:] == ' '): say('space:', en[:60], '|', other[:60])
        if seen.setdefault(en, other) != other: say('twice:', en[:60])
    # An octal escape takes up to three digits: a digit of the text right behind one is never read as part of it.
    (here / (lang + '.inl')).write_text(''.join('    { "%s",\n      "%s" },\n' % (en, esc(other)) for en, other in seen.items()), encoding='ascii')
    print(lang, len(seen), 'texts,', bad, 'to look at')
    return bad
sys.exit(sum(make(l) for l in ('fr', 'de', 'es', 'pt')) > 0)
