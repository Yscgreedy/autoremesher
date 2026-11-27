import re, os
text = open('ARCHITECTURE.md', encoding='utf-8').read()
tick = chr(96)
paths = set(re.findall(tick + r'((?:src|tools|audit|docs|gui)/[A-Za-z0-9_./-]+)' + tick, text))
missing = []
for p in sorted(paths):
    base = p.split(':')[0].rstrip('/')
    if not os.path.exists(base):
        missing.append(base)
print('cited paths:', len(paths), '| missing:', missing if missing else 'none')
fences = text.count(tick * 3)
print('fence markers:', fences, '(even = balanced)')
print('sections:')
for line in text.splitlines():
    if line.startswith('## '):
        print('  ' + line)