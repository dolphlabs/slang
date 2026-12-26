# Python with ctypes: calls, errors, threads, and Ctrl-C still Python's.
import ctypes as c, os, signal, sys, threading, time
L = c.CDLL(sys.argv[1])
L.price_quote.argtypes = [c.c_char_p, c.c_int64, c.POINTER(c.c_int64), c.POINTER(c.c_void_p)]
L.pricing_free.argtypes = [c.c_void_p]
L.price_label.argtypes, L.price_label.restype = [c.c_char_p], c.c_void_p
L.price_spin.argtypes = [c.c_int64]
L.price_parallel.argtypes, L.price_parallel.restype = [c.c_int64], c.c_int64

def quote(sku, qty):
    out, err = c.c_int64(), c.c_void_p()
    if L.price_quote(sku.encode(), qty, c.byref(out), c.byref(err)):
        said = c.string_at(err).decode()
        L.pricing_free(err)
        raise ValueError(said)
    return out.value

assert quote("a", 2) == 3998
for sku, qty, want in [("a", 0, "qty must be positive"), ("boom", 1, "no such sku: boom")]:
    try: quote(sku, qty)
    except ValueError as e: assert want in str(e), e
    else: raise AssertionError(sku)
p = L.price_label("é".encode()); assert c.string_at(p).decode() == "<é>"; L.pricing_free(p)

bad = []
def many():
    for i in range(1, 500):
        if quote("a", i) != i * 1999: bad.append(i)
    if L.price_parallel(4) != 14: bad.append("parallel")
ts = [threading.Thread(target=many) for _ in range(6)]
[t.start() for t in ts]; [t.join() for t in ts]
assert not bad, bad

# a shell's background job starts with it ignored
signal.signal(signal.SIGINT, signal.default_int_handler)
threading.Timer(0.05, lambda: os.kill(os.getpid(), signal.SIGINT)).start()
try:
    L.price_spin(200); time.sleep(5)
except KeyboardInterrupt: pass
else: raise AssertionError("no KeyboardInterrupt")
L.pricing_stop()
print("ok")
