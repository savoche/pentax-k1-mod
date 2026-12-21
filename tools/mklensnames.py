#!/usr/bin/env python3
"""Make src/lensnames.h: built-in short names for the AF Fine Adjustment lens list.
Source: exiftool's Pentax LensType table (code "series id" -> lens name), Pentax lenses of
series 3..8 only, names shortened ("FA 50mm F1.4" -> "FA 50/1.4"). Needs exiftool (perl)."""
import os, re, subprocess
out = subprocess.run(['perl', '-MImage::ExifTool::Pentax', '-e',
    '$t=\\%Image::ExifTool::Pentax::pentaxLensTypes; print "$_|$$t{$_}\\n" for keys %$t'],
    capture_output=True, text=True, check=True).stdout
def short(v):
    v = re.sub(r' or .*', '', v)
    v = re.sub(r'\s*\(SDM unused\)', '', v)
    v = re.sub(r'(?i)smc PENTAX-|HD PENTAX[- ]', lambda m: 'HD ' if m.group(0).upper().startswith('HD') else '', v)
    v = re.sub(r'^PENTAX-', '', v)
    v = re.sub(r'(\d+(?:-\d+)?)mm F([\d.]+(?:-[\d.]+)?)', r'\1/\2', v)
    v = re.sub(r'\s*\[IF\]|\bAL\b|\bED\b|\bDC\b|\bRE\b', '', v)
    v = re.sub(r'(\S+) (Macro|FISH-EYE|SOFT) (\S+)', r'\1 \3 \2', v)
    v = v.replace('Limited', 'Ltd').replace('FISH-EYE', 'Fish').replace('SOFT', 'Soft')
    return re.sub(r'\s+', ' ', v).strip().replace('/4AL', '/4')
ent = {}
for l in out.splitlines():
    if '|' not in l: continue
    k, v = l.split('|', 1)
    m = re.fullmatch(r'([3-8]) (\d+)', k)
    if not m or 'PENTAX' not in v.upper() or 'ADAPTER' in v.upper(): continue
    s, i = int(m.group(1)), int(m.group(2))
    if i > 255: continue
    ent[(s, i)] = short(v)
src = ''.join('"\\%03o\\%03o%s\\0"\n' % (s, i, ent[(s, i)]) for s, i in sorted(ent))
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
open(os.path.join(root, 'src', 'lensnames.h'), 'w').write(
    '/* made by tools/mklensnames.py from exiftool\'s Pentax LensType table: series, id, short name */\n'
    'static const char lens_names[] =\n' + src + '"\\0";\n')
print(len(ent), 'lenses,', sum(len(v) + 3 for v in ent.values()), 'bytes')
