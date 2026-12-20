# turns AD1C's cty.dat (country-files.com) into server/cty.json for the
# panel's callsign lookup.
#   python3 tools/make-cty.py cty.dat server/cty.json
# cty.dat longitudes are west positive, the json is east positive.

import json, re, sys

src, dst = sys.argv[1], sys.argv[2]
text = open(src, encoding='latin-1').read()
head = re.compile(r'^([^:\n]+):\s*(\d+):\s*(\d+):\s*(\w+):\s*([-\d.]+):\s*([-\d.]+):\s*([-\d.]+):\s*(\*?[\w/]+):\s*$', re.M)

ents, pfx, exact = [], {}, {}
heads = list(head.finditer(text))
for n, m in enumerate(heads):
    body = text[m.end():heads[n + 1].start() if n + 1 < len(heads) else len(text)]
    body = body.split(';')[0]
    i = len(ents)
    ents.append([m.group(1).strip(), round(float(m.group(5)), 2), round(-float(m.group(6)), 2)])
    for tok in body.replace('\n', '').split(','):
        tok = tok.strip()
        if not tok:
            continue
        ll = re.search(r'<([-\d.]+)/([-\d.]+)>', tok)
        base = re.sub(r'\(.*?\)|\[.*?\]|<.*?>|\{.*?\}|~.*?~', '', tok)
        val = [i, round(float(ll.group(1)), 2), round(-float(ll.group(2)), 2)] if ll else i
        if base.startswith('='):
            exact[base[1:]] = val
        else:
            pfx[base] = val

json.dump({'e': ents, 'p': pfx, 'x': exact}, open(dst, 'w'), separators=(',', ':'))
print(len(ents), 'entities,', len(pfx), 'prefixes,', len(exact), 'exact calls')
