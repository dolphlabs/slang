import time, tomllib
d = open('data/doc.toml', 'rb').read().decode()
ms = []
for i in range(7):
    t0 = time.perf_counter(); tomllib.loads(d); ms.append((time.perf_counter() - t0) * 1000)
print('python tomllib ms', [round(x, 1) for x in ms]); print('median', round(sorted(ms)[3], 1))
