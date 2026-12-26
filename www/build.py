#!/usr/bin/env python3
"""Build the slang documentation site.

Design rules, in order of importance:

1. ONE SOURCE OF TRUTH. Nothing here restates what the repository
   already says. Guide prose comes from README.md sections, the native
   package API comes from the NatSig tables in src/codegen/pkg_*/sigs.c,
   and source package APIs come from the `pub` declarations in
   stdlib/**/*.sl. A site that duplicates its own repo drifts from it
   within a month, and stale docs are worse than none.

   One deliberate exception: www/llms-small.md, the language on one
   page for a model's context window. A digest cannot be pulled from
   README sections, so it is written by hand, and kept honest instead:
   every code block in it is compiled and run by tests/run_tests.sh, and
   its package index is generated here from the same data as api.json.

2. AGENTS ARE FIRST-CLASS READERS. Every page ships a Markdown twin at
   the same path, linked from the HTML head. /llms.txt indexes the site
   for a model, /llms-small.txt is the language on one page (about 3k
   tokens), /llms-full.txt is the whole thing as one plain-text
   document, and /api.json is the machine-readable API index. Content is
   in the HTML itself -- JavaScript only adds theme, search and motion,
   so a fetch with no JS engine still gets everything.

3. NO DEPENDENCIES. Python 3 standard library only. Someone cloning this
   repo can build the docs without a package manager, a lockfile, or a
   network connection.

Usage:  python3 www/build.py [--out docs]
"""

import argparse
import html
import json
import os
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Who builds this. Stated once here and threaded through the HTML, the
# Markdown twins, llms.txt and api.json -- an agent reading the plain
# text should learn it as readily as someone looking at the footer.
ORG = "Dolphlabs"
ORG_ENTITY = "Dolph Tech Limited"
ORG_URL = "https://dolphlabs.com"
WWW = ROOT / "www"

# Where the site is served. Canonical links must be absolute, and the
# host serves clean URLs (it 301s /x/index.html -> /x/ and /x.html -> /x),
# so every page declares the clean form or search engines file the
# .html spelling under "Page with redirect".
SITE_URL = os.environ.get("SLANG_SITE_URL",
                          "https://slang.dolphlabs.com").rstrip("/")

# --------------------------------------------------------------------
# Site map: which README sections become which page.
#
# Keyed by output path. `sections` names README headings verbatim; the
# builder pulls each heading and everything under it, up to the next
# heading of the same or higher level. Order here is the order on the
# page and in the navigation.
# --------------------------------------------------------------------

PAGES = [
    {
        "path": "index.html",
        "title": "slang",
        "tagline": "A statically typed language built primarily for "
                   "server-side and network programming. Compiles to C.",
        "kind": "home",
        "nav": "Home",
        "sections": ["Quick start"],
    },
    {
        "path": "guide/index.html",
        "title": "Language guide",
        "tagline": "Values, types, and the shape of a slang program.",
        "kind": "doc",
        "nav": "Guide",
        "sections": ["Language tour", "Built-ins", "Types",
                     "Numeric conversion rules",
                     "Bitwise operations and integer literals"],
    },
    {
        "path": "guide/data.html",
        "title": "Data types",
        "tagline": "bytes, lists, maps, structs and generic structs.",
        "kind": "doc",
        "nav": "Data types",
        "sections": ["bytes", "Lists `[T]`", "Maps `map[K]V`", "Structs",
                     "Generic structs", "Generic functions"],
    },
    {
        "path": "guide/errors.html",
        "title": "Errors",
        "tagline": "opt, result and fault -- and the rule for choosing.",
        "kind": "doc",
        "nav": "Errors",
        "sections": ["Option / Result",
                     "Error model: `opt` vs `result` vs `fault`"],
    },
    {
        "path": "guide/functions.html",
        "title": "Function values",
        "tagline": "Functions as values, deliberately without closures.",
        "kind": "doc",
        "nav": "Functions",
        "sections": ["Function values"],
    },
    {
        "path": "concurrency/index.html",
        "title": "Concurrency",
        "tagline": "M:N green threads, channels, select and mutex.",
        "kind": "doc",
        "nav": "Concurrency",
        "sections": ["Concurrency"],
    },
    {
        "path": "testing/index.html",
        "title": "Testing",
        "tagline": "slangc test, with assert and panic.",
        "kind": "doc",
        "nav": "Testing",
        "sections": ["Testing"],
    },
    {
        "path": "tooling/index.html",
        "title": "Tooling",
        "tagline": "Testing, race detection, profiling, task dumps, LSP and CLI tools.",
        "kind": "doc",
        "nav": "Tooling",
        "sections": ["Tooling"],
    },
    {
        "path": "bench/index.html",
        "title": "Benchmarks",
        "tagline": "Every cross-language run, including the ones slang loses.",
        "kind": "bench",
        "nav": "Benchmarks",
        "sections": [],
    },
    {
        "path": "packages/index.html",
        "title": "Packages",
        "tagline": "The standard library, and how imports resolve.",
        "kind": "packages",
        "nav": "Packages",
        "sections": ["Standard packages"],
    },
    {
        "path": "interop/index.html",
        "title": "C interop",
        "tagline": "Calling C, and the safety rules that come with it.",
        "kind": "doc",
        "nav": "C interop",
        "sections": ["C interop", "Packages (Go/Odin style)"],
    },
    {
        "path": "internals/index.html",
        "title": "How it works",
        "tagline": "The compiler pipeline, memory management, the scheduler.",
        "kind": "doc",
        "nav": "Internals",
        "sections": ["How it works", "Memory management", "Project layout"],
    },
    {
        "path": "limitations/index.html",
        "title": "Limitations",
        "tagline": "What slang does not do, stated plainly.",
        "kind": "doc",
        "nav": "Limitations",
        "sections": ["Known limitations"],
    },
]

# Package pages are generated from extracted API data; this table adds
# the one thing source cannot carry -- which README section describes it.
DOC_ERRORS = []

PACKAGE_SECTIONS = {
    "time": ["`time`"],
    "timez": ["`timez`"],
    "net": ["`net`", "TLS"],      # TLS lives in net as net.tls_*
    "json": ["`json`"],
    "proc": ["`proc`"],
    "fs": ["`fs`"],
    "os": ["`os`"],
    "io": ["`io`"],
    "log": ["`log`"],
    "crypto": ["`crypto`"],
    "sql": ["`sql`"],
    "regex": ["`regex`"],
    "http2": ["`http2`"],
    "http3": ["`http3`"],
    "strings": ["`strings`"],
    "unicode": ["`unicode`"],
    "encoding": ["`encoding`"],
    "c": ["`c`"],
    "compress": ["`compress`"],
    "math": ["`math`"],
    "math/stats": ["`math/stats`"],
    "math/numtheory": ["`math/numtheory`"],
    "math/big": ["`math/big`"],
    "math/finance": ["`math/finance`"],
    "math/interp": ["`math/interp`"],
    "math/geo": ["`math/geo`"],
    "math/optimize": ["`math/optimize`"],
    "math/shard": ["`math/shard`"],
    "math/sketch": ["`math/sketch`"],
    "math/vec": ["`math/vec`"],
    "byteutil": ["`byteutil`"],
    "rand": ["`rand`"],
    "decimal": ["`decimal`"],
    "csv": ["`csv`"],
    "cache": ["`cache`"],
    "toml": ["`toml`"],
    "yaml": ["`yaml`"],
    "x509": ["`x509`"],
    "xml": ["`xml`"],
    "zip": ["`zip` and `tar`"],
    "tar": ["`zip` and `tar`"],
    "builder": ["`builder`"],
    "flags": ["`flags`"],
    "sort": ["`sort`"],
    "uuid": ["`uuid`"],
    "http": ["`http`"],
    "httpc": ["`httpc`"],
    "websocket": ["`websocket`"],
    "runtime": ["`runtime`"],
    "oidc": ["`oidc`"],
    "acme": ["`acme`"],
    "lease": ["`lease`"],
    "balance": ["`balance`"],
    "memcache": ["`memcache`"],
    "envelope": ["`envelope`"],
    "otp": ["`otp`"],
    "idempotency": ["`idempotency` and `outbox`"],
    "outbox": ["`idempotency` and `outbox`"],
    "msgpack": ["`msgpack` and `cbor`"],
    "cbor": ["`msgpack` and `cbor`"],
    "crdt": ["`crdt`"],
    "singleflight": ["`singleflight`"],
    "resilience": ["`resilience`"],
    "multipart": ["`multipart`"],
    "sse": ["`sse`"],
    "smtp": ["`smtp`"],
    "trace": ["`trace`"],
    "metrics": ["`metrics`"],
    "proxyproto": ["`proxyproto`"],
    "protobuf": ["`protobuf`"],
    "pool": ["`pool`"],
    "context": ["`context`"],
    "webauthn": ["`webauthn`"],
    "dns": ["`dns`"],
    "pg": ["`pg`"],
    "mysql": ["`mysql`"],
    "redis": ["`redis`"],
    "nats": ["`nats`"],
    "s3": ["`s3`"],
    "sigv4": ["`sigv4`"],
    "template": ["`template`"],
}

# --------------------------------------------------------------------
# Extraction: the API index
# --------------------------------------------------------------------

# NatArgKind -> the slang type a caller actually writes.
ARGKIND = {
    "NA_INT": "int",
    "NA_I64": "int",
    "NA_F64": "float",
    "NA_STR": "str",
    "NA_BYTES": "bytes",
    "NA_RAWPTR": "rawptr",
    "NA_UNTIL": "until",
    "NA_STR_FAULT": "str",
    "NA_ARR_STR": "[str]",
    "NA_ARR_BYTES": "[bytes]",
    "NA_WIRE": "wire",
    "NA_NUM": "T",
    "NA_NUM_INT": "T",
    "NA_NUM_FLT": "T",
    "NA_VEC": "[float]|[f32]",
    "0": "",
}


def native_package_names():
    """The list the compiler itself uses. Read from loader.c so that a
    package added there cannot silently go undocumented -- a package with
    no NatSig table (json, whose calls are type-directed rather than
    fixed-arity) still gets a page from its README section."""
    text = (ROOT / "src" / "loader.c").read_text(encoding="utf-8")
    m = re.search(r"NATIVE_PKGS\[\]\s*=\s*\{(.*?)\};", text, re.S)
    if not m:
        return []
    names = []
    for macro in re.findall(r"(PKG_[A-Z0-9_]+_NAME)", m.group(1)):
        # the import path from the package's own header ("math/vec"),
        # falling back to the macro's stem
        value = None
        for h in (ROOT / "src" / "codegen").glob("pkg_*/pkg_*.h"):
            hm = re.search(r"#define\s+%s\s+\"([^\"]+)\"" % macro,
                           h.read_text(encoding="utf-8"))
            if hm:
                value = hm.group(1)
                break
        names.append(value or macro[len("PKG_"):-len("_NAME")].lower())
    return names


def extract_native_packages():
    """Parse the NatSig tables that define every compiler-provided
    package. These are the authoritative list: if a function is callable
    from slang, it has a row here."""
    pkgs = {}
    for sigs in sorted((ROOT / "src" / "codegen").glob("pkg_*/sigs.c")):
        text = sigs.read_text(encoding="utf-8")
        # {"pkg", "name", nargs, {KINDS}, "ret", is_tls}
        row = re.compile(
            r'\{\s*"([a-z0-9_/]+)"\s*,\s*"([a-z0-9_]+)"\s*,\s*(\d+)\s*,'
            r'\s*\{([^}]*)\}\s*,\s*(NULL|"[^"]*")\s*,\s*(\d+)\s*\}')
        for m in row.finditer(text):
            pkg, name, nargs, kinds, ret, is_tls = m.groups()
            kinds = [k.strip() for k in kinds.split(",") if k.strip()]
            params = [ARGKIND.get(k, k) for k in kinds][:int(nargs)]
            ret = None if ret == "NULL" else ret.strip('"').replace("@", "T")
            pkgs.setdefault(pkg, {"name": pkg, "kind": "native",
                                  "items": []})
            pkgs[pkg]["items"].append({
                "name": name,
                "params": params,
                "ret": ret,
                "tls": bool(int(is_tls)),
                "sig": "%s.%s(%s)%s" % (
                    pkg, name, ", ".join(params),
                    " -> " + ret if ret else ""),
            })
    return pkgs


DECL = re.compile(
    r"^pub\s+(fn|struct|gc\s+struct|let)\s+([A-Za-z_][A-Za-z0-9_]*)")
# `impl Name {` at column 0 opens a block whose indented `pub fn`s are
# methods, documented as Name.method; a `}` at column 0 closes it.
IMPL = re.compile(r"^impl\s+([A-Za-z_][A-Za-z0-9_]*)\s*\{")
METHOD = re.compile(r"^\s+pub\s+fn\s+([A-Za-z_][A-Za-z0-9_]*)")


def extract_source_packages():
    """Parse `pub` declarations out of stdlib source, with the comment
    block immediately above each one as its documentation. This is the
    convention every slang package is expected to follow -- write a
    comment above a `pub` item and it becomes that item's docs."""
    pkgs = {}
    stdlib = ROOT / "stdlib"
    if not stdlib.is_dir():
        return pkgs
    for sl in sorted(stdlib.rglob("*.sl")):
        # the import path: "sort", or "math/stats" for a nested package
        # (whose first component may be a native package of its own)
        pkg = "/".join(sl.relative_to(stdlib).parent.parts)
        lines = sl.read_text(encoding="utf-8").splitlines()
        impl = None
        for i, line in enumerate(lines):
            im = IMPL.match(line)
            if im:
                impl = im.group(1)
                continue
            if impl and line.startswith("}"):
                impl = None
                continue
            m = DECL.match(line)
            if m:
                kind, name = m.group(1), m.group(2)
            else:
                mm = METHOD.match(line) if impl else None
                if not mm:
                    continue
                kind, name = "fn", impl + "." + mm.group(1)
            # walk back over a contiguous run of // comments
            doc = []
            j = i - 1
            while j >= 0 and lines[j].lstrip().startswith("//"):
                doc.append(lines[j].lstrip()[2:].strip())
                j -= 1
            doc.reverse()
            # a banner of dashes is a section divider, not documentation
            while doc and set(doc[0]) <= set("- "):
                doc.pop(0)
            # a fn signature may span lines: join them up to the `{` that
            # opens the body (slangc doc reads it the same way)
            sig = line
            if kind == "fn":
                k = i
                while "{" not in lines[k] and k + 1 < len(lines) and k < i + 20:
                    k += 1
                    sig += " " + lines[k]
                sig = sig.split("{", 1)[0]
            sig = re.sub(r"\s+", " ", sig.rstrip().rstrip("{").strip())
            sig = re.sub(r"^pub\s+", "", sig)
            if kind == "fn":
                sig = re.sub(r",\s*([)\]>])", r"\1", sig)
                sig = re.sub(r"([(\[<])\s+", r"\1", sig)
            pkgs.setdefault(pkg, {"name": pkg, "kind": "source",
                                  "items": []})
            pkgs[pkg]["items"].append({
                "name": name,
                "decl": kind.replace("gc struct", "struct"),
                "sig": sig,
                "doc": " ".join(doc).strip(),
                "file": str(sl.relative_to(ROOT)),
                "line": i + 1,
            })
    return pkgs


# --------------------------------------------------------------------
# README sectioning
# --------------------------------------------------------------------

def read_sections(md_path):
    """Split a markdown file into {heading_text: (level, body_lines)}.

    A section owns everything until the next heading at the same or a
    higher level, so pulling "Types" brings its `####` subsections with
    it while pulling one `####` does not swallow its siblings."""
    lines = md_path.read_text(encoding="utf-8").splitlines()
    heads = []
    for i, line in enumerate(lines):
        m = re.match(r"^(#{1,6})\s+(.*?)\s*$", line)
        if m:
            heads.append((i, len(m.group(1)), m.group(2)))
    out = {}
    for idx, (i, level, text) in enumerate(heads):
        end = len(lines)
        for j, lv, _ in heads[idx + 1:]:
            if lv <= level:
                end = j
                break
        out[text] = (level, lines[i + 1:end])
    return out


# --------------------------------------------------------------------
# Markdown -> HTML (the subset this repository actually writes)
# --------------------------------------------------------------------

SLANG_KEYWORDS = {
    "let", "fn", "if", "else", "while", "return", "true", "false", "pub",
    "import", "guard", "for", "in", "as", "struct", "gc", "own", "mut",
    "impl", "extern", "link", "spawn", "break", "continue", "unsafe",
    "select", "switch", "case", "default",
}
SLANG_TYPES = {
    "int", "float", "str", "bool", "bytes", "i8", "i16", "i32", "i64",
    "u8", "u16", "u32", "u64", "f32", "map", "opt", "result", "duration",
    "rawptr", "arena", "chan", "join", "wire", "until", "fault", "peer",
    "trip", "mutex", "void", "ptr",
}
SLANG_BUILTINS = {
    "println", "print", "len", "push", "pop", "to_str", "inspect", "to_bytes",
    "some", "none", "ok", "err", "err_of", "exit", "make_chan",
    "chan_send", "chan_recv", "chan_close", "make_mutex", "mutex_lock",
    "mutex_unlock", "mutex_trylock", "join_wait", "spawn", "nullptr",
    "arena_new", "until_of", "until_never", "until_hit", "until_min", "bytes_ptr",
    "to_le", "to_be", "from_le", "from_be", "has", "del",
}

TOKEN = re.compile(r"""
    (?P<comment>//[^\n]*)
  | (?P<string>"(?:\\.|[^"\\])*")
  | (?P<number>\b\d[\w.]*\b)
  | (?P<word>[A-Za-z_][A-Za-z0-9_]*)
  | (?P<op>[{}()\[\];,.:=+\-*/%<>!&|^~?])
""", re.VERBOSE)


# What a fence's info string shows as: blank means slang, which the
# highlighter treats the same way.
CODE_LABELS = {"": "slang", "sl": "slang", "sh": "shell", "bash": "shell",
               "console": "shell", "text": "text", "c": "C", "go": "Go",
               "json": "JSON", "toml": "TOML", "yaml": "YAML", "sql": "SQL"}


def highlight(code, lang):
    """Build-time syntax highlighting. Done here rather than in the
    browser so that the markup is in the HTML a crawler or an agent
    reads, and so the page needs no JavaScript to be legible."""
    if lang not in ("slang", "sl", ""):
        return html.escape(code)
    out, pos = [], 0
    for m in TOKEN.finditer(code):
        out.append(html.escape(code[pos:m.start()]))
        pos = m.end()
        text = html.escape(m.group(0))
        kind = m.lastgroup
        cls = None
        if kind == "comment":
            cls = "c"
        elif kind == "string":
            cls = "s"
        elif kind == "number":
            cls = "n"
        elif kind == "word":
            w = m.group(0)
            if w in SLANG_KEYWORDS:
                cls = "k"
            elif w in SLANG_TYPES:
                cls = "t"
            elif w in SLANG_BUILTINS:
                cls = "b"
            elif code[m.end():m.end() + 1] == "(":
                cls = "f"
        out.append('<span class="%s">%s</span>' % (cls, text) if cls
                   else text)
    out.append(html.escape(code[pos:]))
    return "".join(out)


def inline(text):
    """Inline markdown. Code spans are extracted first and restored last
    so that nothing inside them is treated as markup."""
    spans = []

    def stash(m):
        spans.append(m.group(1))
        return "\x00%d\x00" % (len(spans) - 1)

    text = re.sub(r"`([^`]+)`", stash, text)
    text = html.escape(text)
    text = re.sub(r"\[([^\]]+)\]\(([^)]+)\)",
                  lambda m: '<a href="%s">%s</a>' % (m.group(2), m.group(1)),
                  text)
    text = re.sub(r"\*\*([^*]+)\*\*", r"<strong>\1</strong>", text)
    text = re.sub(r"(?<![\w*])\*([^*\n]+)\*(?![\w*])", r"<em>\1</em>", text)
    text = re.sub(r"\x00(\d+)\x00",
                  lambda m: "<code>%s</code>"
                            % html.escape(spans[int(m.group(1))]), text)
    return text


SLUGS = set()


def md_to_html(lines, heading_shift=0):
    out, i, n = [], 0, len(lines)
    while i < n:
        line = lines[i]

        if line.startswith("```"):
            lang = line[3:].strip()
            body, i = [], i + 1
            while i < n and not lines[i].startswith("```"):
                body.append(lines[i])
                i += 1
            i += 1
            code = "\n".join(body)
            label = CODE_LABELS.get(lang, lang)
            out.append(
                '<div class="code"><div class="code-bar">'
                '<span class="code-lang">%s</span>'
                '<button class="copy" type="button" aria-label="Copy code">'
                'Copy</button></div><pre><code>%s</code></pre></div>'
                % (html.escape(label), highlight(code, lang)))
            continue

        m = re.match(r"^(#{1,6})\s+(.*)$", line)
        if m:
            lv = min(6, len(m.group(1)) + heading_shift)
            text = m.group(2)
            slug = re.sub(r"[^a-z0-9]+", "-",
                          re.sub(r"`", "", text).lower()).strip("-")
            # RESULTS.md holds two runs, each with its own "Verdict" and
            # "Machine" heading; duplicate ids would make every anchor to
            # the second one land on the first.
            if slug in SLUGS:
                k = 2
                while "%s-%d" % (slug, k) in SLUGS:
                    k += 1
                slug = "%s-%d" % (slug, k)
            SLUGS.add(slug)
            out.append('<h%d id="%s">%s<a class="anchor" href="#%s" '
                       'aria-label="Link to this section">#</a></h%d>'
                       % (lv, slug, inline(text), slug, lv))
            i += 1
            continue

        if line.startswith("|") and i + 1 < n and re.match(
                r"^\|[\s:|-]+\|$", lines[i + 1]):
            head = [c.strip() for c in line.strip("|").split("|")]
            i += 2
            rows = []
            while i < n and lines[i].startswith("|"):
                rows.append([c.strip()
                             for c in lines[i].strip("|").split("|")])
                i += 1
            out.append('<div class="tablewrap"><table><thead><tr>'
                       + "".join("<th>%s</th>" % inline(c) for c in head)
                       + "</tr></thead><tbody>"
                       + "".join("<tr>%s</tr>" % "".join(
                           "<td>%s</td>" % inline(c) for c in r)
                           for r in rows)
                       + "</tbody></table></div>")
            continue

        if re.match(r"^\s*[-*]\s+", line) or re.match(r"^\s*\d+\.\s+", line):
            ordered = bool(re.match(r"^\s*\d+\.\s+", line))
            items, base = [], len(line) - len(line.lstrip())
            while i < n:
                cur = lines[i]
                m2 = re.match(r"^(\s*)(?:[-*]|\d+\.)\s+(.*)$", cur)
                if m2 and len(m2.group(1)) <= base:
                    items.append([m2.group(2)])
                    i += 1
                elif items and (cur.strip() == "" or
                                len(cur) - len(cur.lstrip()) > base):
                    if cur.strip() == "":
                        if i + 1 < n and re.match(r"^\s*(?:[-*]|\d+\.)\s+",
                                                  lines[i + 1]):
                            i += 1
                            continue
                        break
                    items[-1].append(cur.strip())
                    i += 1
                else:
                    break
            tag = "ol" if ordered else "ul"
            out.append("<%s>%s</%s>" % (
                tag,
                "".join("<li>%s</li>" % inline(" ".join(it))
                        for it in items),
                tag))
            continue

        if line.startswith(">"):
            body = []
            while i < n and lines[i].startswith(">"):
                body.append(lines[i].lstrip(">").strip())
                i += 1
            out.append("<blockquote>%s</blockquote>"
                       % md_to_html(body, heading_shift))
            continue

        if line.strip() == "":
            i += 1
            continue

        para = []
        while i < n and lines[i].strip() and not lines[i].startswith(
                ("```", "#", "|", ">")) and not re.match(
                r"^\s*(?:[-*]|\d+\.)\s+", lines[i]):
            para.append(lines[i].strip())
            i += 1
        if para:
            out.append("<p>%s</p>" % inline(" ".join(para)))
    return "\n".join(out)


# --------------------------------------------------------------------
# Rendering
# --------------------------------------------------------------------

def rel(depth):
    return "../" * depth if depth else "./"


# The homepage's header links, in its order: the docs and the homepage
# share one header so moving between them is one site. Each link is lit
# for every page in its section.
HEADER_LINKS = [
    ("Guide", "guide/index.html", ("guide/",)),
    ("Concurrency", "concurrency/index.html", ("concurrency/",)),
    ("Packages", "packages/index.html", ("packages/",)),
    ("Tooling", "tooling/index.html", ("tooling/",)),
    ("Benchmarks", "bench/index.html", ("bench/",)),
    ("C interop", "interop/index.html", ("interop/",)),
    ("Internals", "internals/index.html", ("internals/",)),
]

# The sidebar: every top-level page once, grouped for reading order, then
# every package. Page paths not listed here are a build error, so a new
# page cannot quietly go missing from the navigation.
SIDEBAR_GROUPS = [
    ("Start", ["index.html", "guide/index.html", "guide/data.html",
               "guide/errors.html", "guide/functions.html"]),
    ("Build", ["concurrency/index.html", "testing/index.html",
               "tooling/index.html", "packages/index.html",
               "interop/index.html"]),
    ("Under the hood", ["internals/index.html", "bench/index.html",
                        "limitations/index.html"]),
]


def nav_html(pages, current, depth):
    out = []
    for label, path, prefixes in HEADER_LINKS:
        on = any(current.startswith(px) for px in prefixes)
        out.append('<a%s href="%s%s"%s>%s</a>'
                   % (' class="active"' if on else "", rel(depth), path,
                      ' aria-current="page"' if current == path else "",
                      html.escape(label)))
    return "".join(out)


def reading_order(pages_by_path, pkg_names):
    """Every page in the order the sidebar lists it: what previous and
    next walk through."""
    order = [path for _, paths in SIDEBAR_GROUPS for path in paths]
    order += ["packages/%s.html" % n for n in pkg_names]
    return [pages_by_path[p] for p in order if p in pages_by_path]


def sidebar_html(pages_by_path, all_pkgs, current, depth):
    out = []
    for title, paths in SIDEBAR_GROUPS:
        links = []
        for path in paths:
            pg = pages_by_path[path]
            label = "Overview" if path == "index.html" else pg["nav"]
            links.append('<li><a href="%s%s"%s>%s</a></li>'
                         % (rel(depth), path,
                            ' aria-current="page"' if path == current else "",
                            html.escape(label)))
        out.append('<div class="side-group"><p class="side-title">%s</p>'
                   '<ul class="side-list">%s</ul></div>'
                   % (html.escape(title), "".join(links)))
    pkgs = []
    for name in all_pkgs:
        path = "packages/%s.html" % name
        pkgs.append('<li><a href="%s%s"%s>%s</a></li>'
                    % (rel(depth), path,
                       ' aria-current="page"' if path == current else "",
                       html.escape(name)))
    # Open on package pages, where it is the navigation; closed elsewhere,
    # where forty names would push everything else out of sight.
    is_open = current.startswith("packages/")
    out.append('<details class="side-group side-pkgs"%s><summary>Packages'
               '<span class="side-count">%d</span></summary>'
               '<ul class="side-list">%s</ul></details>'
               % (" open" if is_open else "", len(all_pkgs), "".join(pkgs)))
    return "".join(out)


def crumbs_html(page, pages_by_path, depth):
    parts = ['<a href="%sindex.html">Docs</a>' % rel(depth)]
    section = None
    if page["path"].startswith("guide/") and page["path"] != "guide/index.html":
        section = "guide/index.html"
    elif page["kind"] == "package":
        section = "packages/index.html"
    if section:
        parts.append('<a href="%s%s">%s</a>'
                     % (rel(depth), section,
                        html.escape(pages_by_path[section]["nav"])))
    if page["path"] != "index.html":
        parts.append('<span aria-current="page">%s</span>'
                     % html.escape(page["nav"]))
    return '<span class="sep" aria-hidden="true">/</span>'.join(parts)


def pager_html(order, page, depth):
    paths = [p["path"] for p in order]
    if page["path"] not in paths:
        return ""
    i = paths.index(page["path"])
    cells = []
    if i > 0:
        prev = order[i - 1]
        cells.append('<a class="prev" href="%s%s"><span class="dir">Previous'
                     '</span><span class="name">%s</span></a>'
                     % (rel(depth), prev["path"], html.escape(prev["nav"])))
    if i + 1 < len(order):
        nxt = order[i + 1]
        cells.append('<a class="next" href="%s%s"><span class="dir">Next'
                     '</span><span class="name">%s</span></a>'
                     % (rel(depth), nxt["path"], html.escape(nxt["nav"])))
    return '<nav class="pager" aria-label="Previous and next">%s</nav>' % "".join(cells)


def page_html(tpl, *, title, tagline, body, depth, nav, mdpath, canonical,
              extra_head="", hero="", sidebar="", crumbs="", pager=""):
    return (tpl
            .replace("{{SIDEBAR}}", sidebar)
            .replace("{{CRUMBS}}", crumbs)
            .replace("{{PAGER}}", pager)
            .replace("{{HOME}}", rel(depth))
            .replace("{{TITLE}}", html.escape(title))
            .replace("{{TAGLINE}}", html.escape(tagline))
            .replace("{{BODY}}", body)
            .replace("{{NAV}}", nav)
            .replace("{{ROOT}}", rel(depth))
            .replace("{{MD}}", mdpath)
            .replace("{{HERO}}", hero)
            .replace("{{CANONICAL}}", html.escape(canonical))
            .replace("{{SITE_URL}}", html.escape(SITE_URL))
            .replace("{{EXTRA_HEAD}}", extra_head))


def canonical_url(path):
    clean = re.sub(r"(^|/)index\.html$", r"\1", path)
    clean = re.sub(r"\.html$", "", clean)
    return "%s/%s" % (SITE_URL, clean)


def clean_path(path):
    """guide/index.html -> guide/, guide/data.html -> guide/data,
    index.html -> "" : the form the host serves without a redirect."""
    if path == "index" or path.endswith("/index"):
        return path[:-len("index")]
    return path


# A relative link to a page this build writes. An absolute URL never
# matches: the colon after its scheme is outside the character class.
PAGE_HREF = re.compile(
    r'href="((?:\./|(?:\.\./)+)?)([A-Za-z0-9_/-]+)\.html(#[^"]*)?"')


def clean_links(markup):
    """Pages are generated with .html links, which also work when the
    files are opened from disk, and served with clean ones: the host 301s
    every .html address, so each click would otherwise cost a redirect.
    The single-file build keeps the .html form and maps it to its views."""
    def sub(m):
        target = m.group(1) + clean_path(m.group(2))
        return 'href="%s%s"' % (target or "./", m.group(3) or "")
    return PAGE_HREF.sub(sub, markup)


def sitemap_xml(pages):
    urls = "".join("  <url><loc>%s</loc></url>\n"
                   % html.escape(canonical_url(p["path"])) for p in pages)
    return ('<?xml version="1.0" encoding="UTF-8"?>\n'
            '<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n'
            '%s</urlset>\n' % urls)


def md_twin(title, tagline, sections_md):
    head = "# %s\n\n> %s\n\n" % (title, tagline)
    body = "\n\n".join(p.strip() for p in sections_md if p.strip())
    foot = ("\n\n---\n\nslang is built and maintained by **%s** "
            "(%s) — %s\n" % (ORG, ORG_ENTITY, ORG_URL))
    return head + body + foot


def build(out_dir):
    out = Path(out_dir)
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    tpl = (WWW / "theme" / "base.html").read_text(encoding="utf-8")
    readme = read_sections(ROOT / "README.md")

    native = extract_native_packages()
    for name in native_package_names():
        native.setdefault(name, {"name": name, "kind": "native",
                                 "items": []})
    source = extract_source_packages()
    all_pkgs = dict(sorted({**native, **source}.items()))
    eco = load_ecosystem()
    version = read_version()

    pages = list(PAGES)
    for name in all_pkgs:
        pages.append({
            "path": "packages/%s.html" % name,
            "title": name,
            "tagline": "Package %s." % name,
            "kind": "package",
            "nav": name,
            "sections": [],
            "_pkg": name,
        })

    navpages = [p for p in PAGES]
    pages_by_path = {p["path"]: p for p in pages}
    listed = {path for _, paths in SIDEBAR_GROUPS for path in paths}
    for p in PAGES:
        if p["path"] not in listed:
            DOC_ERRORS.append("page %r is in no SIDEBAR_GROUPS entry"
                              % p["path"])
    order = reading_order(pages_by_path, list(all_pkgs))
    search = []
    llms_parts = []
    single_pages = []

    for p in pages:
        depth = p["path"].count("/")
        body_parts, md_parts = [], []
        SLUGS.clear()

        if p["kind"] == "home":
            body_parts.append(home_body())
            md_parts.append(home_md())

        if p["kind"] == "package":
            pkg = all_pkgs[p["_pkg"]]
            # Both of these used to be a warning on stderr, and a package
            # page quietly shipped as a bare API list -- twice: `encoding`
            # was never listed here, and `compress` lost its README section
            # to an overlapping edit. Each time the warning was lost in the
            # build output. A package page without its explanation is a
            # broken page, so the build now refuses to produce one.
            if pkg["name"] not in PACKAGE_SECTIONS:
                DOC_ERRORS.append("package %r has no PACKAGE_SECTIONS entry"
                                  % pkg["name"])
            for sec in PACKAGE_SECTIONS.get(pkg["name"], []):
                prose = readme.get(sec)
                if not prose:
                    DOC_ERRORS.append("package %r: README section %r is "
                                      "missing" % (pkg["name"], sec))
                    continue
                body_parts.append(md_to_html(prose[1], heading_shift=1))
                md_parts.append("\n".join(prose[1]).strip())
            body_parts.append(api_html(pkg))
            md_parts.append(api_md(pkg))
        else:
            for name in p["sections"]:
                sec = readme.get(name)
                if not sec:
                    print("  ! missing README section: %r" % name,
                          file=sys.stderr)
                    continue
                lvl, lines = sec
                shift = 1 - lvl + 1
                body_parts.append(
                    "<h2 id=\"%s\">%s</h2>" % (
                        re.sub(r"[^a-z0-9]+", "-",
                               name.replace("`", "").lower()).strip("-"),
                        inline(name)))
                body_parts.append(md_to_html(lines, heading_shift=shift))
                md_parts.append("## %s\n\n%s" % (name.replace("`", ""),
                                                 "\n".join(lines).strip()))

        if p["kind"] == "bench":
            body_parts.append(bench_body())
            md_parts.append(bench_md())
            results = ROOT / "bench" / "RESULTS.md"
            if results.exists():
                raw = results.read_text(encoding="utf-8").splitlines()
                body_parts.append(md_to_html(raw, heading_shift=1))
                md_parts.append("\n".join(raw).strip())
            else:
                print("  ! bench/RESULTS.md not found", file=sys.stderr)

        if p["kind"] == "packages":
            body_parts.append(package_index_html(all_pkgs, eco, depth))
            md_parts.append(package_index_md(all_pkgs, eco))

        mdrel = re.sub(r"\.html$", ".md", p["path"])
        body = "\n".join(body_parts)
        target = out / p["path"]
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(clean_links(page_html(
            tpl, title=p["title"], tagline=p["tagline"], body=body,
            depth=depth, nav=nav_html(navpages, p["path"], depth),
            mdpath=rel(depth) + mdrel,
            canonical=canonical_url(p["path"]),
            hero=HERO if p["kind"] == "home" else "",
            sidebar=sidebar_html(pages_by_path, all_pkgs, p["path"], depth),
            crumbs=crumbs_html(p, pages_by_path, depth),
            pager=pager_html(order, p, depth),
        )), encoding="utf-8")

        twin = md_twin(p["title"], p["tagline"], md_parts)
        (out / mdrel).write_text(twin, encoding="utf-8")

        single_pages.append({"path": p["path"], "title": p["title"],
                             "tagline": p["tagline"], "body": body,
                             "nav": p.get("nav"), "kind": p["kind"]})
        search.append({"kind": "package" if p["kind"] == "package" else "page",
                       "title": p["title"],
                       "url": clean_path(re.sub(r"\.html$", "", p["path"])),
                       "tagline": p["tagline"],
                       "text": re.sub(r"\s+", " ",
                                      re.sub(r"<[^>]+>", " ", body))[:4000]})
        llms_parts.append("# %s\n\n%s\n" % (p["title"], twin))

    for e in eco:
        search.append({
            "kind": "package",
            "title": e["name"],
            "url": "packages/#eco-%s" % e["name"],
            "tagline": "%s (%s) — %s" % (e["category"], e["tag"], e["summary"]),
            "text": " ".join([e["name"], e["category"], e["tag"], e["summary"]]
                             + e.get("keywords", [])),
        })

    # The palette finds functions as well as pages: every API item, with
    # the anchor its package page gives it.
    for name, pkg in all_pkgs.items():
        for it in pkg["items"]:
            anchor = re.sub(r"[^a-z0-9]+", "-", it["name"].lower()).strip("-")
            search.append({"kind": "api",
                           "title": "%s.%s" % (name, it["name"]),
                           "name": it["name"],
                           "url": "packages/%s#%s" % (name, anchor),
                           "sig": it["sig"],
                           "text": (it.get("doc") or "")[:300]})

    # ---- agent surfaces ----
    (out / "search.json").write_text(
        json.dumps(search, separators=(",", ":")), encoding="utf-8")
    (out / "packages.json").write_text(
        json.dumps(packages_json_payload(version, all_pkgs, eco), indent=2),
        encoding="utf-8")
    (out / "api.json").write_text(
        json.dumps({
            "project": "slang",
            "version": version,
            "maintainer": {"name": ORG, "entity": ORG_ENTITY,
                           "url": ORG_URL},
            "packages": all_pkgs,
            "ecosystem": eco,
        }, indent=2), encoding="utf-8")

    llms = ["# slang",
            "",
            "> A statically typed language built primarily for "
            "server-side and network programming -- that is the focus, "
            "not a limit. Compiles to C. M:N green threads, memory "
            "managed by reference counting with no collector pauses, and "
            "native packages. Built and "
            "maintained by %s (%s), %s." % (ORG, ORG_ENTITY, ORG_URL),
            "",
            "Start with /llms-small.txt: the whole language on one page, "
            "about 3k tokens, enough to write correct slang. Every page on "
            "this site has a Markdown twin at the same path with a .md "
            "extension. /api.json is the machine-readable index of every "
            "package and function. /llms-full.txt is this entire site as "
            "one plain-text document.",
            "",
            "## Pages", ""]
    for p in pages:
        llms.append("- [%s](%s): %s" % (
            p["title"], re.sub(r"\.html$", ".md", p["path"]), p["tagline"]))
    (out / "llms.txt").write_text("\n".join(llms) + "\n", encoding="utf-8")
    (out / "llms-full.txt").write_text("\n\n".join(llms_parts),
                                       encoding="utf-8")
    (out / "llms-small.txt").write_text(llms_small(all_pkgs),
                                        encoding="utf-8")

    for asset in ("style.css", "app.js", "favicon.svg", "favicon.ico",
                  "favicon-32.png", "apple-touch-icon.png"):
        shutil.copy(WWW / "theme" / asset, out / asset)
    # The homepage's fonts and logo, so the docs are the same site on any
    # host (the deployed site overlays its own copies of the same files).
    for sub in ("fonts", "brand"):
        shutil.copytree(WWW / "theme" / sub, out / sub)
    (out / ".nojekyll").write_text("", encoding="utf-8")

    # Cloudflare Pages reads _headers; GitHub Pages ignores the file, so
    # shipping it costs nothing and fixes two things on Cloudflare.
    #
    # text/plain rather than text/markdown for the .md twins: both are
    # defensible, but text/markdown makes some browsers DOWNLOAD the file
    # instead of showing it, and these pages are meant to be readable by
    # a person who clicked "Markdown version" as much as by a program.
    #
    # The CORS header is what lets a tool running on another origin fetch
    # api.json or llms.txt at all. Without it the agent-facing half of
    # this site is only reachable by things that ignore the browser's
    # same-origin rules.
    #
    # X-Robots-Tag keeps the agent surfaces out of search results without
    # blocking them: robots.txt would stop crawlers fetching them at all,
    # noindex only stops them being listed. Each .md twin duplicates an
    # HTML page, so indexing it only splits that page's ranking, and Google
    # otherwise reports them as "Crawled - currently not indexed".
    (out / "_headers").write_text("""/*.md
  Content-Type: text/plain; charset=utf-8
  Access-Control-Allow-Origin: *
  X-Robots-Tag: noindex

/*.txt
  Content-Type: text/plain; charset=utf-8
  Access-Control-Allow-Origin: *
  X-Robots-Tag: noindex

/*.json
  Content-Type: application/json; charset=utf-8
  Access-Control-Allow-Origin: *
  X-Robots-Tag: noindex

/*
  X-Content-Type-Options: nosniff
  Referrer-Policy: strict-origin-when-cross-origin
""", encoding="utf-8")
    (out / "robots.txt").write_text(
        "User-agent: *\nAllow: /\n\nSitemap: %s/sitemap.xml\n" % SITE_URL,
        encoding="utf-8")
    # No <lastmod>: the build has no honest per-page date, and a date that
    # changes on every build teaches crawlers to ignore it.
    (out / "sitemap.xml").write_text(sitemap_xml(single_pages),
                                     encoding="utf-8")

    write_single_file(out, tpl, single_pages)

    n_items = sum(len(p["items"]) for p in all_pkgs.values())
    print("built %d pages, %d packages, %d API items -> %s"
          % (len(pages), len(all_pkgs), n_items, out))


# How many function names each package shows in llms-small.txt's index.
# Enough to tell a model what exists; the package page has the rest, and
# listing redis's 144 in full would cost more than the language itself.
LLMS_SMALL_NAMES = 12


def llms_small(pkgs):
    """www/llms-small.md plus an index of every package's functions,
    generated from the same data as api.json so it cannot drift."""
    body = (WWW / "llms-small.md").read_text(encoding="utf-8").rstrip()
    lines = ["", "", "## Package index", "",
             "Each package's functions, first %d at most. Signatures: "
             "`/packages/<name>.md`." % LLMS_SMALL_NAMES, ""]
    for name, pkg in pkgs.items():
        fns = list(dict.fromkeys(
            i["name"] for i in pkg["items"] if i.get("decl", "fn") == "fn"))
        if not fns:
            lines.append("- %s: see /packages/%s.md" % (name, name))
            continue
        shown = ", ".join(fns[:LLMS_SMALL_NAMES])
        more = len(fns) - LLMS_SMALL_NAMES
        if more > 0:
            shown += " (+%d more)" % more
        lines.append("- %s: %s" % (name, shown))
    return body + "\n".join(lines) + "\n"


def write_single_file(out, tpl, pages):
    """One self-contained HTML file holding the entire site: every page
    inlined, CSS and JS inlined, links rewritten to in-page navigation.

    This is not a gimmick -- it is the copy you can read on a plane, mail
    to someone, or hand to a tool that would rather fetch one URL than
    crawl twenty. It is also the honest way to preview the design without
    deploying anything."""
    css = (WWW / "theme" / "style.css").read_text(encoding="utf-8")
    js = (WWW / "theme" / "app.js").read_text(encoding="utf-8")

    nav = "".join(
        '<a href="#%s" data-go="%s">%s</a>'
        % (slug_of(p["path"]), slug_of(p["path"]), html.escape(p["nav"]))
        for p in pages if p.get("nav") and p["kind"] != "package")

    views = []
    for p in pages:
        body = re.sub(r'href="((?:\./|(?:\.\./)+)?)([a-z0-9/]+)\.html"',
                      lambda m: 'href="#%s"' % slug_of(m.group(2) + ".html"),
                      p["body"])
        views.append(
            '<section class="view" id="%s" hidden>'
            '<header class="page-head"><h1>%s</h1>'
            '<p class="tagline">%s</p></header>%s</section>'
            % (slug_of(p["path"]), html.escape(p["title"]),
               html.escape(p["tagline"]), body))

    doc = (tpl
           .replace("<title>{{TITLE}} — slang</title>",
                    "<title>slang Documentation</title>")
           .replace('<link rel="stylesheet" href="{{ROOT}}style.css">',
                    "<style>%s</style>" % css)
           .replace('<script src="{{ROOT}}app.js" defer></script>',
                    "<script>%s</script><script>%s</script>"
                    % (js, ROUTER_JS))
           .replace("{{TITLE}}", "slang documentation")
           .replace("{{TAGLINE}}",
                    "The whole site, in one file. Built and maintained "
                    "by %s (%s)." % (ORG, ORG_ENTITY))
           .replace("{{NAV}}", nav)
           .replace("{{SIDEBAR}}", '<div class="side-group"><ul class="side-list">%s</ul></div>'
                    % "".join("<li>%s</li>" % a for a in re.findall(r"<a [^>]*>[^<]*</a>", nav)))
           .replace("{{CRUMBS}}", "")
           .replace("{{PAGER}}", "")
           .replace('href="{{HOME}}#install"', 'href="#home"')
           .replace('href="{{HOME}}"', 'href="#home"')
           .replace('href="{{ROOT}}index.html"', 'href="#home"')
           .replace("{{ROOT}}", "")
           .replace("{{MD}}", "llms-full.txt")
           .replace("{{CANONICAL}}", html.escape(canonical_url("offline.html")))
           .replace("{{SITE_URL}}", html.escape(SITE_URL))
           .replace("{{EXTRA_HEAD}}", "")
           .replace("{{HERO}}", HERO)
           .replace("{{BODY}}", "".join(views)))
    # the per-page header is inside each view; drop the outer one
    doc = re.sub(r'<header class="page-head">\s*<h1>\{?\{?TITLE.*?</header>',
                 "", doc, flags=re.S)
    (out / "offline.html").write_text(doc, encoding="utf-8")


def slug_of(path):
    return re.sub(r"[^a-z0-9]+", "-",
                  re.sub(r"(index)?\.html$", "", path)).strip("-") or "home"


ROUTER_JS = """
(function () {
  var views = [].slice.call(document.querySelectorAll('.view'));
  var links = [].slice.call(document.querySelectorAll('[data-go]'));
  var hero = document.querySelector('.hero');
  function show(id) {
    var found = false;
    views.forEach(function (v) {
      var on = v.id === id;
      v.hidden = !on;
      if (on) found = true;
    });
    if (!found && views.length) { views[0].hidden = false; id = views[0].id; }
    if (hero) hero.hidden = (id !== 'home');
    links.forEach(function (a) {
      a.classList.toggle('active', a.getAttribute('data-go') === id);
    });
    document.querySelectorAll('#toc').forEach(function (t) { t.innerHTML = ''; });
    window.scrollTo(0, 0);
  }
  function current() { return (location.hash || '#home').slice(1); }
  window.addEventListener('hashchange', function () { show(current()); });
  show(current());
})();
"""


# --------------------------------------------------------------------
# Page fragments
# --------------------------------------------------------------------

# The hero shows the planned zokor middleware shape, not code that
# compiles today (zokor itself does not exist yet): it is a literal
# here precisely so nothing claims it was read from a working file.
HERO_CODE = """import "http";
import "zokor";

gc struct App {
    name: str,
    requests: int,
    token: str,
}

fn count(c: zokor.Ctx[App], r: http.Response) -> http.Response {
    c.state.requests = c.state.requests + 1;
    r.headers["x-request-count"] = to_str(c.state.requests);
    return r;
}"""

HERO = """
<div class="hero">
  <div class="hero-copy">
    <p class="eyebrow">A <a href="https://dolphlabs.com"
       rel="noopener">Dolphlabs</a> project</p>
    <h1>slang</h1>
    <p class="lede">A statically typed language built <strong>primarily
      for server-side and network programming</strong> &mdash; that is
      where it is aimed, not where it stops. It compiles to C, schedules
      <strong>M:N green threads</strong>, manages memory by reference
      counting with no collector pauses, and ships its standard library
      inside the compiler.</p>
    <div class="cta">
      <a class="btn primary" href="./guide/">Read the guide</a>
      <a class="btn" href="./packages/">Browse packages</a>
      <a class="btn" href="./bench/">Benchmarks</a>
      <a class="btn ghost" href="./llms.txt">llms.txt</a>
    </div>
  </div>
  <div class="hero-demo">
    <div class="demo-head">
      <span class="dot r"></span><span class="dot y"></span>
      <span class="dot g"></span>
      <span class="demo-title">middleware.sl &mdash; zokor preview</span>
    </div>
    <div class="code hero-code"><button class="copy" type="button" aria-label="Copy code">Copy</button><pre><code>""" + highlight(HERO_CODE, "slang") + """</code></pre></div>
  </div>
</div>
"""



BENCH_LEAD_MD = """slang is measured against C, Go, Rust, C#, Java, Python, Bun and
Node.js by [`bench/suite`](https://github.com/dolphlabs/slang/tree/dev/bench/suite):
the same SQL, the same response contracts, the same dataset, and a
conformance gate that runs before anything is timed, so a language that
fails to build or fails conformance is reported as failed, not
measured -- a number here means the implementation actually did the
work. Two tiers: **light** (raw HTTP connection handling, CPU +
allocation throughput) and **heavy** (a Postgres-backed JSON API and a
big-data batch job), full contract in
[`bench/SPEC.md`](https://github.com/dolphlabs/slang/blob/dev/bench/SPEC.md).

The full record below is reproduced verbatim from `bench/RESULTS.md`,
including the runs where slang loses and the runs that are only
partial. **RPS alone is not a win**: a result worth trusting needs
throughput considered alongside tail latency and memory together, on a
dedicated host at the scale the SPEC calls for -- not whichever single
number happens to flatter one runtime."""


def bench_body():
    return """
<p>slang is measured against <strong>C, Go, Rust, C#, Java, Python, Bun
  and Node.js</strong> by
  <a href="https://github.com/dolphlabs/slang/tree/dev/bench/suite"><code>bench/suite</code></a>:
  the same SQL, the same response contracts, the same dataset, and a
  <strong>conformance gate that runs before anything is timed</strong>
  &mdash; a language that fails to build or fails conformance is
  reported as failed, not measured, so a number here means the
  implementation actually did the work, not just that it ran.</p>

<p>Two tiers: <strong>light</strong> (raw HTTP connection handling, CPU
  + allocation throughput) and <strong>heavy</strong> (a Postgres-backed
  JSON API and a big-data batch job). Full contract in
  <a href="https://github.com/dolphlabs/slang/blob/dev/bench/SPEC.md"><code>bench/SPEC.md</code></a>.
  The full record below is reproduced verbatim from
  <code>bench/RESULTS.md</code>, including the runs where slang loses
  and the runs that are only partial.</p>

<blockquote><p><strong>RPS alone is not a win.</strong> A result worth
  trusting needs throughput considered alongside tail latency and
  memory together, measured on a dedicated host at the scale the SPEC
  calls for &mdash; not whichever single number happens to flatter one
  runtime. Benchmarks that quote only the number that flatters them
  are the reason nobody believes benchmarks.</p></blockquote>

<h2 id="also-measured">Also measured
  <a class="anchor" href="#also-measured">#</a></h2>

<p>Beyond the cross-language comparison, <code>stress_test/</code> holds
  a scaling suite for slang on its own: request-count scaling from 10k
  to 100k, concurrency scaling to 2,000 connections, per-endpoint
  characterisation, a breaking-point probe, a soak test, CPU profiles,
  and a concurrent-task curve with no network in the way at all. Its
  write-up is
  <code>stress_test/reports/stress_report.html</code>.</p>
"""


def bench_md():
    return BENCH_LEAD_MD


def home_body():
    return """
<section class="features">
  <article>
    <h3>Concurrency that is actually concurrent</h3>
    <p><code>spawn</code> submits a green task onto striped, work-stealing
      run queues. Channels, <code>select</code> and <code>mutex</code> park
      the <em>task</em>, never the OS thread, so a blocked handler costs a
      queue slot rather than one of the pool's threads.</p>
  </article>
  <article>
    <h3>Errors you cannot quietly drop</h3>
    <p><code>opt[T]</code> for absent data, <code>result[T, E]</code> for
      bad data, <code>fault</code> for a bad world. <code>guard let x = r
      else |e|</code> binds the error so it can be logged
      rather than thrown away.</p>
  </article>
  <article>
    <h3>C is the runtime, not a foreign country</h3>
    <p>slang emits C and shells out to <code>cc</code>. Calling a C library
      is <code>extern fn</code> plus a linker flag &mdash; no bindings
      generator, no FFI marshalling layer, no second build system.</p>
  </article>
  <article>
    <h3>Built for agents to read</h3>
    <p>Every page here has a Markdown twin at the same URL, the whole site
      is one file at <code>/llms-full.txt</code>, and every package and
      function is indexed in <code>/api.json</code>.</p>
  </article>
</section>
"""


def home_md():
    return (
        "slang is a statically typed language built primarily for "
        "server-side and network programming -- that is the focus, not a "
        "limit. It compiles to C, schedules M:N green threads, "
        "manages memory by reference counting with no collector pauses, "
        "and ships its standard library inside the compiler.\n")


def api_html(pkg):
    rows = []
    for it in pkg["items"]:
        if pkg["kind"] == "native":
            sig = it["sig"]
            doc = ""
            meta = ' <span class="tag">OpenSSL</span>' if it["tls"] else ""
        else:
            sig = it["sig"]
            doc = it.get("doc", "")
            meta = (' <span class="src">%s:%d</span>'
                    % (html.escape(it["file"]), it["line"]))
        anchor = re.sub(r"[^a-z0-9]+", "-", it["name"].lower()).strip("-")
        rows.append(
            '<div class="api-item" id="%s">'
            '<div class="api-sig"><code>%s</code>%s'
            '<a class="anchor" href="#%s">#</a></div>%s</div>'
            % (anchor, highlight(sig, "slang"), meta, anchor,
               '<p class="api-doc">%s</p>' % inline(doc) if doc else ""))
    if not rows:
        return ""
    return ('<h2 id="api">API<a class="anchor" href="#api">#</a></h2>'
            '<div class="api">%s</div>' % "".join(rows))


def api_md(pkg):
    if not pkg["items"]:
        return ""
    out = ["## API", ""]
    for it in pkg["items"]:
        out.append("### `%s`" % it["sig"])
        if it.get("doc"):
            out.append("")
            out.append(it["doc"])
        out.append("")
    return "\n".join(out)


def load_ecosystem():
    p = WWW / "ecosystem.json"
    if not p.exists():
        return []
    return json.loads(p.read_text(encoding="utf-8")).get("packages", [])


def read_version():
    m = re.search(r"^VERSION\s*=\s*(\S+)",
                  (ROOT / "Makefile").read_text(encoding="utf-8"), re.M)
    return m.group(1) if m else "dev"


def packages_json_payload(version, pkgs, eco):
    builtin = []
    for name, pkg in pkgs.items():
        syms = list(dict.fromkeys(it["name"] for it in pkg["items"]))[:20]
        builtin.append({
            "name": name,
            "kind": pkg["kind"],
            "url": "packages/%s" % name,
            "items": len(pkg["items"]),
            "symbols": syms,
        })
    return {
        "project": "slang",
        "version": version,
        "builtin": builtin,
        "ecosystem": eco,
    }


def package_index_html(pkgs, eco, depth):
    total = len(pkgs) + len(eco)
    filter_bar = (
        '<div class="pkg-filter" id="pkg-filter">'
        '<input id="pkg-search" class="pkg-search" type="search" '
        'placeholder="Filter packages by name, topic, or symbol (e.g. http, jwt, kafka, zokor)" '
        'autocomplete="off" spellcheck="false" aria-label="Filter packages">'
        '<div class="pkg-pills" role="group" aria-label="Package kind">'
        '<button class="pkg-pill" type="button" data-pkg-filter="all" aria-pressed="true">All</button>'
        '<button class="pkg-pill" type="button" data-pkg-filter="source" aria-pressed="false">Standard library</button>'
        '<button class="pkg-pill" type="button" data-pkg-filter="native" aria-pressed="false">Native</button>'
        '<button class="pkg-pill" type="button" data-pkg-filter="ecosystem" aria-pressed="false">Ecosystem</button>'
        '</div>'
        '<span class="pkg-filter-count" id="pkg-count">%d packages</span>'
        '</div>'
        '<p class="pkg-empty" id="pkg-empty" hidden>No packages match this filter.</p>'
        % total
    )
    cards = []
    for name, pkg in pkgs.items():
        kind_code = "native" if pkg["kind"] == "native" else "source"
        kind_label = ("compiler-provided" if kind_code == "native"
                      else "source package")
        syms = " ".join(it["name"] for it in pkg["items"][:20]).lower()
        hay = html.escape("%s %s %s" % (name.lower(), kind_label, syms))
        cards.append(
            '<a class="pkg-card" href="%s%s.html" data-pkg-kind="%s" '
            'data-pkg-search="%s">'
            '<h3>%s</h3><p class="pkg-kind">%s</p>'
            '<p class="pkg-count">%d public items</p></a>'
            % (rel(depth) + "packages/", name, kind_code, hay,
               html.escape(name), kind_label, len(pkg["items"])))
    out = [
        filter_bar,
        '<h2 class="pkg-section-head" id="all-packages">Built-in packages'
        '<a class="anchor" href="#all-packages">#</a></h2>',
        '<div class="pkg-grid">%s</div>' % "".join(cards),
    ]
    if eco:
        eco_cards = []
        for e in eco:
            hay = html.escape(" ".join(
                [e["name"], e["category"], e["tag"], e["summary"]]
                + e.get("keywords", [])).lower())
            install = ""
            if e.get("pkg_line"):
                install = (
                    '<div class="pkg-install">'
                    '<code title="Add to slang.project">%s</code>'
                    '<a class="pkg-link" href="%s">Repo ↗</a></div>'
                    % (html.escape(e["pkg_line"]), html.escape(e["repo"])))
            else:
                install = (
                    '<div class="pkg-install">'
                    '<span>%s</span>'
                    '<a class="pkg-link" href="%s">Repo ↗</a></div>'
                    % (html.escape(e["kind"]), html.escape(e["repo"])))
            eco_cards.append(
                '<article class="pkg-card pkg-eco" id="eco-%s" '
                'data-pkg-kind="ecosystem" data-pkg-search="%s">'
                '<h3><a href="%s">%s</a>'
                '<span class="pkg-ver">%s</span></h3>'
                '<p class="pkg-kind">%s</p>'
                '<p class="pkg-summary">%s</p>%s</article>'
                % (html.escape(e["name"]), hay, html.escape(e["repo"]),
                   html.escape(e["name"]), html.escape(e["tag"]),
                   html.escape(e["category"]), html.escape(e["summary"]),
                   install))
        out.append(
            '<h2 class="pkg-section-head" id="ecosystem-packages">'
            'Official ecosystem &amp; tools'
            '<a class="anchor" href="#ecosystem-packages">#</a></h2>')
        out.append('<div class="pkg-grid pkg-grid-eco">%s</div>'
                   % "".join(eco_cards))
    return "".join(out)


def package_index_md(pkgs, eco):
    out = ["## Built-in packages", ""]
    for name, pkg in pkgs.items():
        out.append("- [%s](packages/%s.md) -- %s, %d public items"
                   % (name, name,
                      "compiler-provided" if pkg["kind"] == "native"
                      else "source package", len(pkg["items"])))
    if eco:
        out.extend(["", "## Official ecosystem & tools", ""])
        for e in eco:
            tail = (" (`%s`)" % e["pkg_line"]) if e.get("pkg_line") else ""
            out.append("- [%s](%s) (%s, `%s`) -- %s%s"
                       % (e["name"], e["repo"], e["category"], e["tag"],
                          e["summary"], tail))
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(ROOT / "docs"))
    args = ap.parse_args()
    build(args.out)
    if DOC_ERRORS:
        for e in DOC_ERRORS:
            print("error: " + e, file=sys.stderr)
        print("docs build FAILED: %d package page(s) would ship without "
              "their README explanation" % len(DOC_ERRORS), file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
