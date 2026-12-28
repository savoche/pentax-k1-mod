#!/usr/bin/env python3
"""Build card/K1/MENU.BIN = loader (linked at 0x48F00000) + header + relocatable module + reloc table.
Needs clang, ld.lld and the llvm binutils (llvm-objcopy, llvm-nm, llvm-readelf). Run from the repo root."""
import subprocess, struct, re, hashlib, sys, os
EXTRA = os.environ.get('K1_CFLAGS', '').split()
ROOT = os.path.dirname(os.path.abspath(__file__)); SRC = os.path.join(ROOT, 'src'); OUT = os.path.join(ROOT, 'build')
os.makedirs(OUT, exist_ok=True)
F = ['--target=armv7a-none-eabi', '-marm', '-mfloat-abi=soft', '-Os', '-ffreestanding', '-fno-builtin', '-nostdlib',
     '-fno-pic', '-mno-movt', '-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
     '-mno-unaligned-access', '-Wall', '-Werror']
CMDS = ['k1poll', 'k1lens']
def run(*a): return subprocess.run(a, check=True, capture_output=True, text=True, cwd=OUT).stdout
S = lambda f: os.path.join(SRC, f)
run('clang', *F, '-I', SRC, '-c', S('loader.c'), '-o', 'loader.o')
run('ld.lld', '-T', S('loader.ld'), 'loader.o', '-o', 'loader.elf', '-e', 'k1load')
run('llvm-objcopy', '-O', 'binary', 'loader.elf', 'loader.bin')
VER = open(os.path.join(ROOT, 'VERSION')).read().strip() + os.environ.get('K1_BUILD', '')   # e.g. K1_BUILD=-H13
run('clang', *F, *EXTRA, '-DK1MOD_VERSION="' + VER + '"', '-I', SRC, '-c', S('k1mod.c'), '-o', 'menu.o')
open(os.path.join(OUT, 'menu.ld'), 'w').write('SECTIONS { . = 0; .text : { *(.text*) *(.rodata*) } . = ALIGN(4); __img_end = .; '
                           '.bss (NOLOAD) : { *(.bss*) *(COMMON) } __bss_end = .; /DISCARD/ : { *(.ARM.*) *(.comment) } }')
run('ld.lld', '-T', 'menu.ld', '--emit-relocs', 'menu.o', '-o', 'menu.elf', '-e', '0')
secs = run('llvm-readelf', '-S', 'menu.elf')
assert not re.search(r'\.data', secs), 'no .data allowed (statics must be bss or const)'
run('llvm-objcopy', '-O', 'binary', '--only-section=.text', 'menu.elf', 'menu.bin')
img = open(os.path.join(OUT, 'menu.bin'), 'rb').read(); img += b'\0' * (-len(img) % 4)
sym = {}
for l in run('llvm-nm', 'menu.elf').split('\n'):
    p = l.split()
    if len(p) == 3: sym[p[2]] = int(p[0], 16)
bss = sym['__bss_end'] - sym['__img_end']
rels = []
for l in run('llvm-readelf', '-r', 'menu.elf').split('\n'):
    m = re.match(r'([0-9a-f]{8})\s+[0-9a-f]+\s+(R_ARM_\w+)', l)
    if not m: continue
    off, kind = int(m.group(1), 16), m.group(2)
    if kind in ('R_ARM_CALL', 'R_ARM_JUMP24', 'R_ARM_PREL31', 'R_ARM_NONE'): continue
    assert kind == 'R_ARM_ABS32', (kind, hex(off))
    rels.append(off)
# sanity: every relocated word must point inside the module (image or bss)
for o in rels:
    v = struct.unpack_from('<I', img, o)[0]; assert v < sym['__bss_end'], (hex(o), hex(v))
cmds = b''.join(struct.pack('<16sI', n.encode(), sym[n]) for n in CMDS) + b'\0' * 20 * (8 - len(CMDS))
ldr = open(os.path.join(OUT, 'loader.bin'), 'rb').read(); ldr += b'\0' * (-len(ldr) % 4)
assert sym.get('k1_hdr') is None
lsym = {l.split()[2]: int(l.split()[0], 16) for l in run('llvm-nm', 'loader.elf').split('\n') if len(l.split()) == 3}
assert lsym['k1_hdr'] - 0x48F00000 == len(ldr), (hex(lsym['k1_hdr']), len(ldr))
payload = img + b''.join(struct.pack('<I', o) for o in rels)
LIMIT = 0x6000 - 0x30                       # SYS_rcftb / readfile read at most size - 0x30 bytes
HDR = 6 * 4 + len(cmds) + 3 * 4
n1 = min(len(payload), LIMIT - len(ldr) - HDR, int(os.environ.get('K1_N1', '0x5800'), 0))   # split at 0x5800 so MENU2 is always used
CHUNK = int(os.environ.get('K1_CHUNK', str(LIMIT)), 0) & ~3
def rol_sum(b):
    s = 0
    for (w,) in struct.iter_unpack('<I', b): s = ((((s << 5) | (s >> 27)) & 0xFFFFFFFF) + w) & 0xFFFFFFFF
    return s
hdr = struct.pack('<6I', 0x4E4D314B, len(img), bss, len(rels), len(img), len(CMDS)) + cmds + struct.pack('<3I', n1, CHUNK, rol_sum(payload))
parts = [ldr + hdr + payload[:n1]] + [payload[i:i + CHUNK] for i in range(n1, len(payload), CHUNK)]
assert len(parts) <= 9 and all(len(p) <= LIMIT for p in parts), [len(p) for p in parts]
for f in os.listdir(os.path.join(ROOT, 'card', 'K1')):
    if re.fullmatch(r'MENU\d?\.BIN', f): os.remove(os.path.join(ROOT, 'card', 'K1', f))
for i, p in enumerate(parts):
    open(os.path.join(ROOT, 'card', 'K1', 'MENU.BIN' if i == 0 else 'MENU%d.BIN' % (i + 1)), 'wb').write(p)
print('MENU.BIN', VER, ' + '.join(str(len(p)) for p in parts), 'bytes in', len(parts), 'files; module', len(img), 'bss', bss,
      'relocs', len(rels), hashlib.sha256(b''.join(parts)).hexdigest())

if not os.environ.get('K1_CFLAGS'):
    import subprocess, sys
    subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'tools', 'mkbuilder.py')], check=True)
