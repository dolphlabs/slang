import time, xml.etree.ElementTree as ET
data = open('data/feed.xml','rb').read()
ms=[]
for i in range(7):
    t0=time.perf_counter(); ET.fromstring(data); ms.append((time.perf_counter()-t0)*1000)
print('python ElementTree ms', [round(x,1) for x in ms]); print('median', round(sorted(ms)[3],1))
