# Deterministic inputs for the package cost claims in README.md.
import random, sys, os
out = sys.argv[1]; os.makedirs(out, exist_ok=True)
r = random.Random(42)
def word(n): return ''.join(r.choice('abcdefghijklmnopqrstuvwxyz') for _ in range(n))
# RSS feed: 20,000 items, ~3.5 MB
with open(f'{out}/feed.xml','w') as f:
    f.write('<?xml version="1.0" encoding="UTF-8"?>\n<rss version="2.0"><channel><title>bench</title>\n')
    for i in range(20000):
        f.write(f'<item><title>{word(9)}</title><link>https://ex.com/{i}</link>'
                f'<description>{word(7)} &amp; {word(6)}</description>'
                f'<pubDate>0{i%9+1} Dec 2026</pubDate><guid isPermaLink="false">{i}</guid></item>\n')
    f.write('</channel></rss>\n')
# CSV: 120,000 rows, ~8 MB
with open(f'{out}/data.csv','w') as f:
    f.write('id,name,email,city,amount,note\n')
    for i in range(120000):
        note = f'"{word(6)}, {word(5)}"' if i % 7 == 0 else word(9)
        f.write(f'{i},{word(8)},{word(6)}@{word(5)}.com,{word(7)},{r.randint(0,99999)}.{r.randint(0,99):02d},{note}\n')
# TOML: 6,000 tables, ~1.1 MB
with open(f'{out}/doc.toml','w') as f:
    for i in range(6000):
        f.write(f'[server_{i}]\nhost = "{word(10)}.example.com"\nport = {r.randint(1000,65000)}\n'
                f'enabled = {"true" if i%2 else "false"}\nweight = {r.random():.4f}\ntags = ["{word(4)}", "{word(5)}"]\n'
                f'owner = "{word(7)} {word(9)}"\ntimeout_ms = {r.randint(10,9999)}\npath = "/srv/{word(6)}/{word(8)}"\n\n')
# YAML: 5,000 entries, ~1.1 MB
with open(f'{out}/doc.yaml','w') as f:
    f.write('entries:\n')
    for i in range(5000):
        f.write(f'  - id: {i}\n    name: {word(10)}\n    host: "{word(8)}.example.com"\n    port: {r.randint(1000,65000)}\n'
                f'    enabled: {"true" if i%2 else "false"}\n    tags: [{word(4)}, {word(5)}]\n    note: {word(12)} {word(6)}\n'
                f'    owner: "{word(7)} {word(9)}"\n    timeout_ms: {r.randint(10,9999)}\n    path: /srv/{word(6)}/{word(8)}\n')
for n in ['feed.xml','data.csv','doc.toml','doc.yaml']:
    print(n, os.path.getsize(f'{out}/{n}'))
# gzip bomb: 64 MB of zeros in ~65 KB
import gzip
with open(f'{out}/bomb.gz', 'wb') as f:
    f.write(gzip.compress(b'\0' * (64 << 20), 9))
print('bomb.gz', os.path.getsize(f'{out}/bomb.gz'))
