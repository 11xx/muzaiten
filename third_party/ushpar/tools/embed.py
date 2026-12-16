"""Embed exact UTF-8 source bytes for optional authoring builds."""
from pathlib import Path
import sys

print('#include "gw_source.h"')
names = []
for argument in sys.argv[1:]:
    p = Path(argument)
    data = p.read_bytes()
    names.append(p.stem)
    print(f'static const unsigned char src_{p.stem}[] = {{')
    for i in range(0, len(data), 20):
        print('   ', ','.join(map(str,data[i:i+20])), ',')
    print('    0};')
print('const char *gw_builtin_source(gw_style style, size_t *length) {')
print('    switch (style) {')
for i, name in enumerate(names):
    print(f'        case {i}: if (length) *length = sizeof src_{name} - 1; return (const char *)src_{name};')
print('        default: if(length) *length=0; return NULL;')
print('    }\n}')
