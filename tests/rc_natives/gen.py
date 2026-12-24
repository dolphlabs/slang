#!/usr/bin/env python3
"""Generates tests/rc_natives/main.sl and expected.txt.

Calls every pure native function (the packages in PURE: no I/O, no clock)
and checks who owns what. The compiler treats every native's result as a
value the caller owns, and releases a temporary argument as soon as the
call returns. A native that hands back its own argument, or a cached value,
without taking a reference breaks that: strings.escape_html returns its
input when there is nothing to escape, unicode.nfc when the text is already
in that form. The caller then frees a value still in use, or leaks one.

Each case is one call with fixture arguments, made four ways:
  - with arguments that stay in use, and must read the same afterwards;
  - from three tasks at once on those same arguments;
  - with temporaries, released as the call returns, before the result is
    read;
  - with temporaries, and its result thrown away.
All of them must agree (natives in VARIES give a new answer every time, so
only their shape is compared). What frees too early is AddressSanitizer's to
find (tests/sanitize.sh), what leaks --mem-verify's (tests/leaks.sh). The
values themselves are checked by each package's own test.

The signatures are read out of src/codegen/pkg_*/sigs.c, so a native added
to a pure package is tested with default arguments from the day it exists;
run_tests.sh runs --check, which fails until this has been run again.

Usage: python3 tests/rc_natives/gen.py [--check]
"""

import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

PURE = ["strings", "encoding", "unicode", "math", "math/vec", "compress",
        "crypto", "regex"]
# These touch files, sockets, processes, the terminal or the clock: their
# own tests run under the same checks. A new package must be put in one list.
IMPURE = ["fs", "io", "log", "net", "os", "proc", "sql", "time"]

# Default arguments, by kind: case i takes row i, argument j column j.
STR = [
    ['s("plain")', 's("a")', 's("b")'],
    ['s("")', 's("")', 's("")'],
    ['s("Mixed <b>&\\"é\\" $x\\n")', 's("e")', 's("")'],
    ['s("  a,b,,c  ")', 's(",")', 's("--")'],
]
BYTES = [
    ['b("plain bytes")', 'b("key")', 'b("info")', 'b("aad")'],
    ['b("")', 'b("")', 'b("")', 'b("")'],
    ['hx("00ff10807f")', 'hx("ff")', 'b("")', 'hx("00")'],
]
INT = [["3", "2", "1"], ["0", "0", "0"], ["1", "5", "2"]]
FLT = [["0.5", "0.25", "0.75"], ["2.0", "3.0", "4.0"]]
NUM_INT = [["6", "3", "7"], ["40", "8", "5"]]
VEC = [["[1.5, -2.0, 3.0]", "[0.25, 4.0, -1.0]"], ["[2.0]", "[-3.0]"]]
DEFAULTS = {
    "NA_STR": STR, "NA_BYTES": BYTES, "NA_INT": INT, "NA_I64": INT,
    "NA_F64": FLT, "NA_NUM": FLT, "NA_NUM_FLT": FLT, "NA_NUM_INT": NUM_INT,
    "NA_VEC": VEC,
    "NA_ARR_STR": [['[s("a"), s("b")]'], ['[s("one")]'], ['[s(""), s("")]']],
    "NA_ARR_BYTES": [['[b("a"), b("b")]'], ['[b("one")]'], ['[b("")]']],
}
SLANG_TYPE = {
    "NA_STR": "str", "NA_BYTES": "bytes", "NA_INT": "int", "NA_I64": "int",
    "NA_F64": "float", "NA_NUM": "float", "NA_NUM_FLT": "float",
    "NA_NUM_INT": "int", "NA_VEC": "[float]", "NA_ARR_STR": "[str]",
    "NA_ARR_BYTES": "[bytes]", "NA_RAWPTR": "rawptr",
}

K32 = 'hx("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f")'
N12 = 'hx("000102030405060708090a0b")'
RE = "f.re"

# Arguments a function needs to get past its checks, added to the defaults
# (which then exercise its error paths); ONLY replaces them where the
# defaults would panic.
MORE = {
    "strings.join": [('[s("alone")]', 's(",")')],
    "encoding.hex_decode": [('s("00ff41")',)],
    "encoding.base64_decode": [('s("cGxhaW4=")',)],
    "encoding.base64url_decode": [('s("cGxhaW4")',)],
    "encoding.base32_decode": [('s("OBWGC2LO")',)],
    "encoding.base32hex_decode": [('s("E1M62QBE")',)],
    "encoding.crockford_decode": [('s("E1RP2VBE")',)],
    "encoding.url_decode": [('s("a%20b%2Fc")',), ('s("%zz")',)],
    "encoding.form_decode": [('s("a+b%2Fc")',), ('s("%zz")',)],
    "encoding.query_get": [('s("a=1&b=two+words&c")', 's("b")'),
                           ('s("a=1")', 's("a")')],
    "encoding.query_keys": [('s("a=1&b=2&a=3")',)],
    "encoding.float64_from_le": [("encoding.float64_to_le(1.5)",)],
    "encoding.json_tape": [('s("{\\"a\\": [1, \\"x\\", null]}")',)],
    "compress.gunzip": [('need(compress.gzip(b("plain bytes")))', "1000"),
                        ('need(compress.gzip(b("plain bytes")))', "2")],
    "compress.inflate": [('need(compress.deflate(b("plain bytes")))', "1000")],
    "compress.inflate_raw":
        [('need(compress.deflate_raw(b("plain bytes")))', "1000")],
    "compress.unzstd": [('need(compress.zstd(b("plain bytes")))', "1000")],
    "compress.unbrotli": [('need(compress.brotli(b("plain bytes")))', "1000")],
    "compress.unlz4": [('need(compress.lz4(b("plain bytes")))', "1000")],
    "crypto.bcrypt_verify":
        [('b("U*U")',
          's("$2a$05$CCCCCCCCCCCCCCCCCCCCC.E5YPO9kmyuRGyh0XouQYb4YMJKvyOeW")')],
    "crypto.ed25519_public_key": [(K32,)],
    "crypto.ed25519_sign": [(K32, 'b("message")')],
    "crypto.ed25519_verify":
        [("need(crypto.ed25519_public_key(%s))" % K32, 'b("message")',
          'need(crypto.ed25519_sign(%s, b("message")))' % K32)],
    "crypto.ed25519_private_to_pem": [(K32,)],
    "crypto.ed25519_private_from_pem":
        [("needs(crypto.ed25519_private_to_pem(%s))" % K32,)],
    "crypto.ecdsa_p256_public_key": [(K32,)],
    "crypto.ecdsa_p256_sign_sha256": [(K32, 'b("message")')],
    "crypto.ecdsa_p256_verify_sha256":
        [("need(crypto.ecdsa_p256_public_key(%s))" % K32, 'b("message")',
          "b2(f.p256_sig)")],
    "crypto.ecdsa_p256_private_to_pem": [(K32,)],
    "crypto.ecdsa_p256_private_from_pem":
        [("needs(crypto.ecdsa_p256_private_to_pem(%s))" % K32,)],
    "crypto.rsa_public_n": [("s(f.rsa)",)],
    "crypto.rsa_public_e": [("s(f.rsa)",)],
    "crypto.rsa_sign_sha256": [("s(f.rsa)", 'b("message")')],
    "crypto.rsa_sign_pss_sha256": [("s(f.rsa)", 'b("message")')],
    "crypto.rsa_verify_sha256":
        [("need(crypto.rsa_public_n(f.rsa))",
          "need(crypto.rsa_public_e(f.rsa))", 'b("message")',
          'need(crypto.rsa_sign_sha256(f.rsa, b("message")))')],
    "crypto.rsa_verify_pss_sha256":
        [("need(crypto.rsa_public_n(f.rsa))",
          "need(crypto.rsa_public_e(f.rsa))", 'b("message")',
          "b2(f.pss_sig)")],
    "crypto.rsa_encrypt_oaep_sha1": [("s(f.rsa)", 'b("message")')],
    "crypto.rsa_encrypt_oaep_sha256": [("s(f.rsa)", 'b("message")')],
    "crypto.rsa_decrypt_oaep_sha1": [("s(f.rsa)", "b2(f.oaep1)")],
    "crypto.rsa_decrypt_oaep_sha256": [("s(f.rsa)", "b2(f.oaep256)")],
    "crypto.x509_der": [("s(f.cert)",)],
    "crypto.x509_fields": [("need(crypto.x509_der(f.cert))",)],
    "crypto.x509_check_host":
        [("need(crypto.x509_der(f.cert))", 's("svc.internal")')],
    "crypto.x509_verify":
        [("need(crypto.x509_der(f.cert))", "s(f.cert)", 's("svc.internal")',
          "0", 's("server")')],
    "crypto.x509_csr":
        [("s(f.p256)", 's("svc.internal")', '[s("DNS:svc.internal")]')],
    "crypto.x509_self_signed":
        [("s(f.p256)", 's("svc.internal")', '[s("DNS:svc.internal")]', "30")],
    "unicode.encode": [("233",), ("55296",)],
    "unicode.truncate": [('s("caf\\u{e9}s")', "4"), ('s("short")', "100")],
    # the second is composed already, which takes composing it to find out
    "unicode.nfc": [('s("cafe\\u{301}")',), ('s("q\\u{301}")',)],
    "unicode.nfd": [('s("caf\\u{e9}")',)],
    "unicode.fold": [('s("STRASSE \\u{c9}")',), ('s("caf\\u{e9}")',)],
}
for _a in ("aes256gcm", "chacha20poly1305"):
    MORE["crypto.%s_seal" % _a] = [(K32, N12, 'b("data")', 'b("aad")')]
    MORE["crypto.%s_open" % _a] = [
        (K32, N12, 'need(crypto.%s_seal(%s, %s, b("data"), b("aad")))'
         % (_a, K32, N12), 'b("aad")')]
MORE["crypto.seal"] = [(K32, 'b("data")', 'b("aad")')]
MORE["crypto.open"] = [
    (K32, 'need(crypto.seal(%s, b("data"), b("aad")))' % K32, 'b("aad")')]

_SHORT = ('b("password")', 'b("1234567890abcdef")')
ONLY = {
    "strings.copy_into": [('b("0123456789")', "2", 'b("abc")', "0", "3")],
    "strings.from_bytes": [('b("Plain")', "0", "5"), ('b("Plain")', "1", "3"),
                           ('b("")', "0", "0")],
    "strings.from_bytes_lower": [('b("PLAIN")', "0", "5"),
                                 ('b("")', "0", "0")],
    "strings.find_field": [('b("Host: a\\r\\nAge: 3\\r\\n")', 's("age")'),
                           ('b("")', 's("")')],
    "encoding.xor_mask": [('b("payload")', 'hx("01020304")', 'b("")'),
                          ('b("payload")', 'hx("01020304")', 'b("head")')],
    "encoding.csv_record": [('b("a,\\"b\\",c\\nd")', "0", "44", "34", "0"),
                            ('b("a")', "0", "44", "34", "1")],
    "crypto.pbkdf2_sha256": [_SHORT + ("2", "32"), _SHORT + ("0", "32")],
    "crypto.argon2id_raw": [_SHORT + ("1", "64", "1", "32"),
                            _SHORT + ("0", "64", "1", "32")],
    "crypto.argon2id_verify": [
        # without OpenSSL 3.2 there is no Argon2: both are errors then
        _SHORT + ('(crypto.argon2id_raw(b("password"), '
                  'b("1234567890abcdef"), 1, 64, 1, 32) ?? b("none"))',
                  "1", "64", "1")],
    "crypto.scrypt": [_SHORT + ("16", "1", "1", "32"),
                      _SHORT + ("15", "1", "1", "32")],
    "crypto.rsa_generate": [("2048",), ("7",)],
    "math.isqrt": [("40",)],
    "math.align_up": [("5", "8")],
    "math.align_down": [("13", "8")],
    "math.acosh": [("1.5",)],
    "math/vec.top_k": [("[1.5, -2.0, 3.0]", "2")],
    "math/vec.scores": [("[1.0, 2.0]", "[1.0, 0.0, 0.0, 1.0]", "2")],
    "math/vec.top_k_dot": [("[1.0, 2.0]", "[1.0, 0.0, 0.0, 1.0]", "2", "1")],
    "math/vec.top_k_cosine":
        [("[1.0, 2.0]", "[1.0, 0.0, 0.0, 1.0]", "2", "2")],
    "math/vec.to_f64": [("vec.to_f32([1.5, -2.0])",)],
    "math/vec.dequantize": [("vec.quantize([1.5, -2.0])",)],
    "math/vec.dot_q": [("vec.quantize([1.5, -2.0])",
                        "vec.quantize([0.5, 1.0])")],
    "regex.groups": [(RE,)],
    "regex.is_match": [(RE, 's("x=12")'), (RE, 's("")')],
    "regex.is_match_bytes": [(RE, 'b("x=12")')],
    "regex.find": [(RE, 's("x=12")'), (RE, 's("none")')],
    "regex.find_at": [(RE, 's("x=12 y=3")', "4")],
    "regex.find_bytes": [(RE, 'b("x=12")')],
    "regex.find_bytes_at": [(RE, 'b("x=12 y=3")', "4")],
}
# to_f64 is the one vector function that starts from an [f32]
ARG_TYPES = {"math/vec.to_f64": ["[f32]"]}

# A new answer each call: a random key, nonce, padding or serial.
VARIES = {
    "crypto.rand", "crypto.seal", "crypto.ed25519_generate",
    "crypto.ecdsa_p256_generate", "crypto.ecdsa_p256_sign_sha256",
    "crypto.rsa_generate", "crypto.rsa_sign_pss_sha256",
    "crypto.rsa_encrypt_oaep_sha1", "crypto.rsa_encrypt_oaep_sha256",
    "crypto.x509_csr", "crypto.x509_self_signed",
}
# Slow (a new RSA key) or changing an argument in place: one task only.
ALONE = {"crypto.rsa_generate", "strings.copy_into", "math/vec.normalize"}
# Change their first argument, so it does not read the same afterwards.
MUTATES = {"strings.copy_into", "math/vec.normalize"}

# Natives over a handle that lives across calls, and those that return
# nothing, written out below; gen.py checks each one is really called.
SCRIPT = '''
// ---- handles and in-place kernels ------------------------------------------

fn stream(open_w: rawptr, codec: int) -> bytes {
    let out: [bytes] = [];
    // temporaries: the writer must not remember where they were
    if codec == 0 {
        push(out, need(compress.zstd_write(open_w, b("first part, "))));
        push(out, need(compress.zstd_flush(open_w)));
        push(out, need(compress.zstd_write(open_w, b("second part"))));
        push(out, need(compress.zstd_finish(open_w)));
    } else if codec == 1 {
        push(out, need(compress.brotli_write(open_w, b("first part, "))));
        push(out, need(compress.brotli_flush(open_w)));
        push(out, need(compress.brotli_write(open_w, b("second part"))));
        push(out, need(compress.brotli_finish(open_w)));
    } else {
        push(out, need(compress.lz4_write(open_w, b("first part, "))));
        push(out, need(compress.lz4_flush(open_w)));
        push(out, need(compress.lz4_write(open_w, b("second part"))));
        push(out, need(compress.lz4_finish(open_w)));
    }
    return strings.join_bytes(out, b(""));
}

fn handles() -> int {
    let bad = 0;
    let want = b("first part, second part");
    guard let zw = compress.zstd_writer(3) else { return 1; }
    let z = stream(zw, 0);
    guard let zr = compress.zstd_reader(1000) else { return 1; }
    let half = len(z) / 2;
    let zo = need(compress.zstd_read(zr, z[..half])) + need(compress.zstd_read(zr, z[half..]));
    compress.zstd_reader_close(zr);
    if zo != want { bad += 1; }
    guard let bw = compress.brotli_writer(5) else { return 1; }
    let br = stream(bw, 1);
    guard let brr = compress.brotli_reader(1000) else { return 1; }
    half = len(br) / 2;
    let bo = need(compress.brotli_read(brr, br[..half])) + need(compress.brotli_read(brr, br[half..]));
    compress.brotli_reader_close(brr);
    if bo != want { bad += 1; }
    guard let lw = compress.lz4_writer(0) else { return 1; }
    let l = stream(lw, 2);
    guard let lr = compress.lz4_reader(1000) else { return 1; }
    half = len(l) / 2;
    let lo = need(compress.lz4_read(lr, l[..half])) + need(compress.lz4_read(lr, l[half..]));
    compress.lz4_reader_close(lr);
    if lo != want { bad += 1; }
    // a reader that stops part-way through, on a refused read
    guard let zr2 = compress.zstd_reader(4) else { return 1; }
    if let _over = compress.zstd_read(zr2, z) { bad += 1; }
    compress.zstd_reader_close(zr2);
    return bad;
}

fn kernels() -> int {
    let a = [1.0, 2.0, 3.0];
    vec.scale(a, 2.0);
    vec.axpy(0.5, [2.0, 2.0, 2.0], a);
    vec.add(a, [1.0, 1.0, 1.0]);
    vec.sub(a, [2.0, 2.0, 2.0]);
    vec.mul(a, [2.0, 2.0, 2.0]);
    if inspect(a) != "[4, 8, 12]" { return 1; }
    return 0;
}

fn views() -> int {
    let ar = arena_new(64);
    let w = ar.wire(8);
    for i in 0..8 { w[i] = 65 + i; }
    let whole = strings.from_wire(w, 0, 8);
    let low = strings.from_wire_lower(w, 2, 5);
    let none_of = strings.from_wire(w, 3, 3);
    let bad = 0;
    if whole + low + none_of != "ABCDEFGHcde" { bad += 1; }
    if strings.from_wire(w, 0, 2) + strings.from_wire_lower(w, 0, 2) != "ABab" { bad += 1; }
    return bad;
}
'''
IN_SCRIPT = {
    "strings.from_wire", "strings.from_wire_lower", "math/vec.scale",
    "math/vec.axpy", "math/vec.add", "math/vec.sub", "math/vec.mul",
    "regex.free",
} | {"compress.%s_%s" % (c, op) for c in ("zstd", "brotli", "lz4")
     for op in ("writer", "write", "flush", "finish", "reader", "read",
                "reader_close")}

PRELUDE = '''// Generated by gen.py in this directory: edit that, then run
// python3 tests/rc_natives/gen.py. gen.py says what this tests.
import "compress";
import "crypto";
import "encoding";
import "math";
import "math/vec";
import "regex";
import "strings";
import "unicode";

// A new str or bytes on the heap: a literal is static, and counts nothing.
fn s(x: str) -> str {
    return strings.from_bytes(to_bytes(x), 0, len(x));
}

fn b(x: str) -> bytes {
    return to_bytes(x);
}

fn b2(x: bytes) -> bytes {
    return x[0..len(x)];
}

fn hx(x: str) -> bytes {
    return encoding.hex_decode(x) ?? b"";
}

fn need(r: result[bytes, str]) -> bytes {
    guard let v = r else |e| { panic("fixture: " + e); }
    return v;
}

fn needs(r: result[str, str]) -> str {
    guard let v = r else |e| { panic("fixture: " + e); }
    return v;
}

gc struct Fix {
    re: rawptr,
    rsa: str,
    p256: str,
    cert: str,
    p256_sig: bytes,
    pss_sig: bytes,
    oaep1: bytes,
    oaep256: bytes,
    fails: int,
}

fn fixtures() -> Fix {
    guard let re = regex.compile(s("([a-z])=([0-9]+)")) else |e| { panic(e); }
    let rsa = needs(crypto.rsa_generate(2048));
    let k = %s;
    let p256 = needs(crypto.ecdsa_p256_private_to_pem(k));
    return Fix {
        re: re, rsa: rsa, p256: p256,
        cert: needs(crypto.x509_self_signed(p256, s("svc.internal"), [s("DNS:svc.internal")], 30)),
        p256_sig: need(crypto.ecdsa_p256_sign_sha256(k, b("message"))),
        pss_sig: need(crypto.rsa_sign_pss_sha256(rsa, b("message"))),
        oaep1: need(crypto.rsa_encrypt_oaep_sha1(rsa, b("message"))),
        oaep256: need(crypto.rsa_encrypt_oaep_sha256(rsa, b("message"))),
        fails: 0,
    };
}

fn fail(f: Fix, what: str) {
    f.fails += 1;
    println("FAIL " + what);
}

fn same(f: Fix, what: str, got: str, want: str) {
    if got != want {
        fail(f, what + ": " + got + " is not " + want);
    }
}

// Two answers of a native that never repeats itself.
fn alike(f: Fix, what: str, got: str, want: str) {
    if len(got) == 0 || strings.has_prefix(got, "ok(") != strings.has_prefix(want, "ok(") {
        fail(f, what + ": " + got + " is not like " + want);
    }
}

// Take the memory a value freed too early would have left behind.
fn churn(n: int) -> int {
    let xs: [str] = [];
    for i in 0..4 {
        push(xs, strings.repeat("~", n));
    }
    return len(xs);
}
''' % K32


def signatures():
    sigs = []
    for path in sorted(glob.glob(os.path.join(ROOT, "src/codegen/pkg_*/sigs.c"))):
        text = re.sub(r"/\*.*?\*/", "", open(path).read(), flags=re.S)
        for m in re.finditer(
                r'\{\s*"([^"]+)",\s*"([^"]+)",\s*(\d+),\s*\{([^}]*)\},\s*'
                r'(NULL|"[^"]*"),\s*[01]\s*\}', text):
            pkg, name, n, kinds, ret = m.groups()
            kinds = [k.strip() for k in kinds.split(",")][:int(n)]
            sigs.append((pkg, name, kinds, None if ret == "NULL" else ret.strip(chr(34))))
        # every entry of a NatSig table must have been understood
        table = re.search(r"const NatSig \w+\[\] = \{(.*?)\n\};", text, re.S)
        if table:
            rows = len(re.findall(r'\{\s*"[^"]+",\s*"[^"]+",\s*\d+,', table[1]))
            got = len(re.findall(
                r'\{\s*"[^"]+",\s*"[^"]+",\s*\d+,\s*\{[^}]*\},\s*'
                r'(?:NULL|"[^"]*"),\s*[01]\s*\}', table[1]))
            if rows != got:
                sys.exit(f"gen.py: read {got} of {rows} signatures in {path}")
    return sigs


def cases(full, kinds):
    if full in ONLY:
        return ONLY[full]
    if not kinds:
        return [()]
    for k in kinds:
        if k not in DEFAULTS:
            sys.exit(f"gen.py: {full} takes {k}: give it arguments in ONLY, "
                     "or call it in SCRIPT and list it in IN_SCRIPT")
    rows = max(len(DEFAULTS[k]) for k in kinds)
    if full.startswith("math."):
        rows = 1  # numbers in, numbers out: one call shows it compiles
    out = []
    for i in range(rows):
        nth = {}
        args = []
        for k in kinds:
            table = DEFAULTS[k]
            row = table[i % len(table)]
            j = nth.get(id(table), 0)
            nth[id(table)] = j + 1
            args.append(row[j % len(row)])
        out.append(tuple(args))
    return out + MORE.get(full, [])


def spelled(full):
    return full.split("/")[-1] + "("


def gen_native(full, kinds, all_args):
    """One function per native, taking its arguments from the cases that
    call it, and one that makes those calls."""
    fn = re.sub(r"[./]", "_", full)
    call = spelled(full)
    types = ARG_TYPES.get(full) or [SLANG_TYPE[k] for k in kinds]
    names = [f"a{i}" for i in range(len(types))]
    counted = [i for i, t in enumerate(types)
               if t not in ("int", "float", "rawptr")]
    params = ", ".join(f"{n}: {t}" for n, t in zip(names, types))
    passed = ", ".join(names)
    varies = full in VARIES
    out = []
    if not counted and not varies:
        # nothing counted goes in: the result alone is checked
        out.append(f"\nfn run_{fn}(f: Fix) {{\n")
        for c, args in enumerate(all_args):
            text = f"inspect({call}{', '.join(args)}))"
            out.append(f'    same(f, "{full} case {c}", {text}, {text});\n')
        out.append("}\n")
        return fn, "".join(out)

    held = ", ".join(["f: Fix", "what: str"] + ([params] if params else []))
    tasks = counted and full not in ALONE
    if tasks:
        out.append(f"\nfn {fn}_task({params}) -> str {{\n"
                   f"    return inspect({call}{passed}));\n}}\n")
    out.append(f"\nfn {fn}_held({held}) -> str {{\n")
    if full not in MUTATES:
        for i in counted:
            out.append(f"    let was{i} = inspect(a{i});\n")
    out.append(f"    let first = inspect({call}{passed}));\n")
    if tasks:
        compare = "alike" if varies else "same"
        out.append(f"    let j1 = spawn {fn}_task({passed});\n"
                   f"    let j2 = spawn {fn}_task({passed});\n"
                   f"    {compare}(f, what, {fn}_task({passed}), first);\n"
                   f'    {compare}(f, what, join_wait(j1) ?? "", first);\n'
                   f'    {compare}(f, what, join_wait(j2) ?? "", first);\n')
    if full not in MUTATES:
        for i in counted:
            out.append(f"    same(f, what, inspect(a{i}), was{i});\n")
    out.append("    return first;\n}\n")

    out.append(f"\nfn run_{fn}(f: Fix) {{\n")
    for c, args in enumerate(all_args):
        what = f'"{full} case {c}"'
        given = ", ".join(args)
        out.append(f"    let first{c} = {fn}_held({', '.join(['f', what, *args])});\n"
                   f"    let r{c} = {call}{given});\n"
                   f"    churn(len(first{c}));\n"
                   f"    {'alike' if varies else 'same'}(f, {what}, inspect(r{c}), first{c});\n")
        if full != "crypto.rsa_generate":
            out.append(f"    {call}{given});\n")
    out.append("}\n")
    return fn, "".join(out)


def generate():
    sigs = signatures()
    known = set(PURE) | set(IMPURE)
    for pkg in {s[0] for s in sigs}:
        if pkg not in known:
            sys.exit(f"gen.py: native package {pkg}: add it to PURE or IMPURE")
    parts = [PRELUDE]
    runs, expected = [], []
    seen = set()
    for pkg in PURE:
        calls = []
        natives = count = 0
        for p, name, kinds, ret in sigs:
            if p != pkg:
                continue
            full = f"{pkg}.{name}"
            seen.add(full)
            natives += 1
            if full in IN_SCRIPT:
                continue
            if ret is None:
                sys.exit(f"gen.py: {full} returns nothing: call it in SCRIPT "
                         "and list it in IN_SCRIPT")
            if ret == "result[rawptr,str]":
                continue  # regex.compile, below
            args = cases(full, kinds)
            fn, text = gen_native(full, kinds, args)
            parts.append(text)
            calls.append(f"run_{fn}")
            count += len(args)
        ident = pkg.replace("/", "_")
        parts.append(f"\nfn run_{ident}(f: Fix) {{\n"
                     + "".join(f"    {c}(f);\n" for c in calls)
                     + f'    println("{pkg}: {natives} natives, {count} cases");\n}}\n')
        runs.append(f"run_{ident}(f);\n")
        expected.append(f"{pkg}: {natives} natives, {count} cases")
    unknown = (set(MORE) | set(ONLY) | VARIES | ALONE | IN_SCRIPT) - seen
    if unknown:
        sys.exit("gen.py: no such native: " + ", ".join(sorted(unknown)))
    script = SCRIPT + REGEX
    for full in IN_SCRIPT | {"regex.compile"}:
        if spelled(full) not in script:
            sys.exit(f"gen.py: {full} is in IN_SCRIPT but SCRIPT never calls it")
    parts.append(script)
    parts.append("\n// ---- main ----\nlet f = fixtures();\n" + "".join(runs)
                 + 'println("handles: " + to_str(handles() + patterns() + views() + kernels()) + " wrong");\n'
                 + "regex.free(f.re);\n"
                 + 'println("failures: " + to_str(f.fails));\n')
    expected += ["handles: 0 wrong", "failures: 0"]
    return "".join(parts), "\n".join(expected) + "\n"


REGEX = '''
fn patterns() -> int {
    // the pattern is a temporary, gone before the handle is used
    let bad = 0;
    for i in 0..4 {
        guard let re = regex.compile(s("^v" + to_str(i) + "+$")) else { return 1; }
        churn(5);
        if !regex.is_match(re, s("v" + to_str(i))) { bad += 1; }
        regex.free(re);
    }
    if let _re = regex.compile(s("(")) { bad += 1; }
    return bad;
}
'''


def main():
    main_sl, expected = generate()
    files = {"main.sl": main_sl, "expected.txt": expected}
    if sys.argv[1:] == ["--check"]:
        for name, want in files.items():
            if open(os.path.join(HERE, name)).read() != want:
                sys.exit(f"tests/rc_natives/{name} is out of date: a native's "
                         "signature or gen.py changed; run "
                         "python3 tests/rc_natives/gen.py")
        return
    for name, text in files.items():
        with open(os.path.join(HERE, name), "w") as f:
            f.write(text)


if __name__ == "__main__":
    main()
