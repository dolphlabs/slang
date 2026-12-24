// A value read out of an object is borrowed: the read takes no reference of
// its own. Each function below reads one, then runs code that replaces it
// where it came from, and then uses it. That was a use-after-free in 120
// of these forms: the callee's parameter, an operand, a loop's list or element
// or a switch's binding was freed while in use (src/codegen/hold.c).
//
// The last section is the other direction: a parameter, loop variable or
// binding changed in place must not release the reference of the caller, the
// list or the value it was read from.
//
// A freed value often still reads back right, so the output alone proves
// little: tests/sanitize.sh runs this under AddressSanitizer, and
// tests/leaks.sh counts what is left at exit.
import "strings";

struct V {
    s: str,
    l: [str],
}

gc struct In {
    s: str,
}

enum E {
    Nil,
    Txt(str),
    Two(In, str),
}

gc struct H {
    f: str,
    b: bytes,
    l: [str],
    v: V,
    m: map[str]str,
    o: opt[str],
    r: result[str, str],
    e: E,
    i: In,
    li: [In],
    n: int,
    oi: opt[In],
}

gc struct G {
    h: H,
    x: str,
}

struct W {
    v: V,
}

gc struct S {
    c: chan[str],
}

struct F {
    f: fn(H, str) -> int,
}

struct Box[T] {
    v: T,
}

impl V {
    fn look(self: &V, h: H) -> int {
        h.v = V { s: mk(), l: [mk()] };
        return len(self.s);
    }
    fn setw(self: &mut V) -> int {
        self.s = mk();
        return 1;
    }
    fn peek(self: &V, g: G) -> int {
        g.h = hub();
        return len(self.s);
    }
    fn setl(self: &mut V, n: str) -> int {
        return len(n) + len(self.s);
    }
}

impl In {
    fn two(self: In, s: str, h: H) -> int {
        wipe(h);
        return len(self.s) + len(s);
    }
    fn sr(self: &In, h: H) -> int {
        h.i = In { s: mk() };
        return len(self.s);
    }
    fn srg(self: &In, g: G) -> int {
        g.h = hub();
        return len(self.s);
    }
    fn swap(self: In, h: H) -> int {
        h.i = In { s: mk() };
        return len(self.s);
    }
}

impl H {
    fn put(self: H, s: str) -> int {
        self.f = mk();
        return len(s);
    }
}

impl Box[T] {
    fn both(self: &Box[T], h: H) -> int {
        return g(h, h.f);
    }
}

fn mk() -> str {
    return "abcdefgh" + to_str(1);
}

fn hub() -> H {
    let m: map[str]str = {};
    m["k"] = mk();
    let r: result[str, str] = ok(mk());
    return H { f: mk(), b: to_bytes(mk()), l: [mk(), mk()], v: V { s: mk(), l: [mk()] }, m: m, o: some(mk()), r: r, e: E.Two(In { s: mk() }, mk()), i: In { s: mk() }, li: [In { s: mk() }], n: 0, oi: some(In { s: mk() }) };
}

fn wipe(h: H) -> str {
    let z = hub();
    h.f = mk();
    h.b = to_bytes(mk());
    h.l = z.l;
    h.v = V { s: mk(), l: [mk()] };
    h.m = z.m;
    h.o = some(mk());
    h.r = ok(mk());
    h.e = E.Txt(mk());
    h.i = In { s: mk() };
    h.li = [In { s: mk() }];
    h.oi = none;
    let junk = [mk(), mk(), mk()];
    return junk[1];
}

fn wn(h: H) -> int {
    wipe(h);
    return 0;
}

fn wg(g: G) -> str {
    g.h = hub();
    return mk();
}

fn g(h: H, s: str) -> int {
    wipe(h);
    return len(s);
}

fn gl(h: H, s: [str]) -> int {
    wipe(h);
    return len(s[0]);
}

fn gb(h: H, s: bytes) -> int {
    wipe(h);
    return len(s) + s[0];
}

fn go(h: H, s: opt[str]) -> int {
    wipe(h);
    return len(s ?? "");
}

fn gr(h: H, s: result[str, str]) -> int {
    wipe(h);
    return len(s ?? "");
}

fn gv(h: H, s: V) -> int {
    wipe(h);
    return len(s.s) + len(s.l[0]);
}

fn ge(h: H, e: E) -> int {
    wipe(h);
    return switch e { case E.Nil { 0 } case E.Txt(s) { len(s) } case E.Two(i, s) { len(i.s) + len(s) } };
}

fn gm(h: H, m: map[str]str) -> int {
    wipe(h);
    return len(m["k"]);
}

fn gi(h: H, i: In) -> int {
    wipe(h);
    return len(i.s);
}

fn rf(v: &V, h: H) -> int {
    wipe(h);
    return len(v.s);
}

fn rg(v: &V, g: G) -> int {
    wg(g);
    return len(v.s);
}

fn mr(v: &mut V, g: G) -> int {
    wg(g);
    v.s = mk();
    return len(v.s);
}

fn id[T](h: H, x: T) -> T {
    wipe(h);
    return x;
}

fn setm(s: &mut str) -> str {
    *s = mk() + "z";
    return mk();
}

fn retf(h: H) -> str {
    return h.f;
}

fn mkc() -> chan[str] {
    return make_chan(1);
}

fn dr1(h: H) -> str {
    defer wipe(h);
    return h.f;
}

fn dr2(h: H) -> V {
    defer wipe(h);
    return h.v;
}

fn dr3(s: str, h: H) -> str {
    defer wipe(h);
    return s;
}

fn dr4(h: H) -> str {
    defer wipe(h);
    let s = h.l[0];
    return s + h.f;
}

fn rr(h: H) -> int {
    return g(h, h.f) + g(h, h.i.s);
}

fn zap(q: [[str]]) -> int {
    q[0] = [mk()];
    return 0;
}

fn bx(b: gc V, s: str) -> int {
    b.s = mk();
    return len(s);
}

fn pf(v: V) -> int {
    v.s = mk();
    return len(v.s);
}

fn pfm(v: V) -> int {
    let q = setm(&mut v.s);
    return len(v.s);
}

fn pfs(v: V) -> int {
    return v.setw() + len(v.s);
}

fn pn(w: W) -> int {
    w.v.s = mk();
    return len(w.v.s);
}

fn pgm(i: In) -> int {
    return seti(&mut i) + len(i.s);
}

fn setp(r: &mut H) -> int {
    r.f = mk();
    r.n = 4;
    r.v.s = mk();
    r.i.s = mk();
    r.l[0] = mk();
    return r.n + len(r.f) + len(r.v.s);
}

fn rin(r: &In) -> int {
    return len(r.s);
}

fn mg(r: &mut H) -> int {
    return g(*r, r.f);
}

fn mg2(r: &mut H) -> int {
    r.i = In { s: r.f };
    r.li = [r.i];
    return g(*r, r.i.s);
}

fn newh(r: &mut H, v: &V) -> int {
    *r = hub();
    return len(v.s);
}

fn newh2(r: &mut H, s: str) -> int {
    *r = hub();
    return len(s);
}

fn mg3(r: &mut H) -> int {
    let t = 0;
    for x in r.l {
        *r = hub();
        t += len(x);
    }
    return t;
}

fn boom(h: H) -> int {
    for x in h.l {
        wipe(h);
        let z = h.l[len(x) + 50];
    }
    return 0;
}

fn rs(s: S) -> str {
    s.c = make_chan(1);
    return mk();
}

fn sete(e: &mut E) {
    *e = E.Nil;
}

fn seti(i: &mut In) -> int {
    *i = In { s: mk() };
    return 1;
}

fn gi2(i: In, n: int) -> int {
    return len(i.s) + n;
}

fn gv2(s: str, n: int) -> int {
    return len(s) + n;
}

fn g2s(a: str, b: str) -> int {
    return len(a) + len(b);
}

fn g2(xs: [V]) -> [V] {
    return xs;
}

fn wng(g: G) -> int {
    wg(g);
    return 0;
}

fn mapk2(h: H) -> str {
    wipe(h);
    return mk();
}

fn dr(v: &mut V, h: H) -> int {
    return g(h, v.s);
}

fn vv(v: &mut V) -> int {
    return gv2(v.s, v.setw());
}

fn pm(s: str) -> int {
    return len(s + setm(&mut s));
}

fn rb(h: H) -> str {
    for x in h.l {
        return x;
    }
    return "";
}

fn other(h: H, a: chan[int], b: chan[int]) -> int {
    let x = chan_recv(a);
    wipe(h);
    chan_send(b, 1);
    return 0;
}

fn waits(s: str, a: chan[int], b: chan[int]) -> int {
    chan_send(a, 1);
    let x = chan_recv(b);
    return len(s);
}

fn show(s: str) {
    println(len(s));
}

fn fnx(h: H, g: G) -> int {
    wg(g);
    h.f = mk();
    return len(h.f) + len(h.l[0]);
}

fn mapk(h: H) -> str {
    wipe(h);
    return "k" + "";
}

fn forp(h: H, xs: [str]) -> int {
    let t = 0;
    for x in xs {
        wipe(h);
        t += len(x);
    }
    return t;
}

fn pre(s: str, h: H) -> int {
    wipe(h);
    let t = s;
    s = mk();
    return len(t) + len(s);
}

fn two(a: str, b: str) -> int {
    return len(a) + len(b);
}

fn if_(h: H) -> str {
    if len(h.f) > 0 {
        return h.f;
    }
    return h.l[0];
}

// ---- replaced while borrowed ----

fn t_arg_str(h: H, g1: G) -> int {
    return g(h, h.f);
}

fn t_arg_list(h: H, g1: G) -> int {
    return gl(h, h.l);
}

fn t_arg_bytes(h: H, g1: G) -> int {
    return gb(h, h.b);
}

fn t_arg_opt(h: H, g1: G) -> int {
    return go(h, h.o);
}

fn t_arg_res(h: H, g1: G) -> int {
    return gr(h, h.r);
}

fn t_arg_val(h: H, g1: G) -> int {
    return gv(h, h.v);
}

fn t_arg_enum(h: H, g1: G) -> int {
    return ge(h, h.e);
}

fn t_arg_map(h: H, g1: G) -> int {
    return gm(h, h.m);
}

fn t_arg_gc(h: H, g1: G) -> int {
    return gi(h, h.i);
}

fn t_arg_elem(h: H, g1: G) -> int {
    return g(h, h.l[0]);
}

fn t_arg_mapv(h: H, g1: G) -> int {
    return g(h, h.m["k"]);
}

fn t_arg_nest(h: H, g1: G) -> int {
    return g(h, h.v.s);
}

fn t_arg_nest2(h: H, g1: G) -> int {
    return g(h, h.i.s);
}

fn t_arg_generic(h: H, g1: G) -> int {
    return len(id(h, h.f));
}

fn t_arg_method(h: H, g1: G) -> int {
    return h.put(h.f);
}

fn t_arg_fnval(h: H, g1: G) -> int {
    let fv: fn(H, str) -> int = g;
    return fv(h, h.f);
}

fn t_arg_later(h: H, g1: G) -> int {
    return g(hub(), h.f + "") + len(h.f);
}

fn t_arg_twoargs(h: H, g1: G) -> int {
    let q = strings.join([h.f, wipe(h)], ",");
    return len(q);
}

fn t_arg_g(h: H, g1: G) -> int {
    fnx(g1.h, g1);
    return 0;
}

fn t_recv_gc(h: H, g1: G) -> int {
    return h.i.swap(h);
}

fn t_recv_ref(h: H, g1: G) -> int {
    return h.v.look(h);
}

fn t_recv_refg(h: H, g1: G) -> int {
    return g1.h.v.peek(g1);
}

fn t_ref_arg(h: H, g1: G) -> int {
    return rf(&h.v, h);
}

fn t_ref_argg(h: H, g1: G) -> int {
    return rg(&g1.h.v, g1);
}

fn t_refmut_g(h: H, g1: G) -> int {
    return mr(&mut g1.h.v, g1);
}

fn t_recv_mut(h: H, g1: G) -> int {
    return h.v.setl(wipe(h));
}

fn t_cat(h: H, g1: G) -> int {
    return len(h.f + wipe(h));
}

fn t_cat3(h: H, g1: G) -> int {
    return len(h.f + "x" + wipe(h));
}

fn t_eq(h: H, g1: G) -> int {
    if h.f == wipe(h) {
        return 1;
    }
    return 0;
}

fn t_lt(h: H, g1: G) -> int {
    if h.f < wipe(h) {
        return 1;
    }
    return 2;
}

fn t_catb(h: H, g1: G) -> int {
    return len(h.b + to_bytes(wipe(h)));
}

fn t_catl(h: H, g1: G) -> int {
    let z = h.l + [wipe(h)];
    return len(z[0]);
}

fn t_eqb(h: H, g1: G) -> int {
    if h.b == to_bytes(wipe(h)) {
        return 1;
    }
    return 0;
}

fn t_native(h: H, g1: G) -> int {
    return len(strings.replace(h.f, "a", wipe(h)));
}

fn t_native3(h: H, g1: G) -> int {
    return strings.count(h.l[1], wipe(h));
}

fn t_push(h: H, g1: G) -> int {
    push(h.l, wipe(h));
    return len(h.l);
}

fn t_index(h: H, g1: G) -> int {
    return len(h.l[wn(h)]);
}

fn t_indexm(h: H, g1: G) -> int {
    let m = h.m;
    return len(h.m[mapk(h)]);
}

fn t_indexb(h: H, g1: G) -> int {
    return h.b[wn(h)];
}

fn t_slice(h: H, g1: G) -> int {
    return len(h.l[wn(h)..1]);
}

fn t_sliceb(h: H, g1: G) -> int {
    return len(h.b[wn(h)..4]);
}

fn t_store_elem(h: H, g1: G) -> int {
    h.l[0] = wipe(h);
    return len(h.l[0]);
}

fn t_store_idx(h: H, g1: G) -> int {
    h.l[wn(h)] = mk();
    return 1;
}

fn t_store_map(h: H, g1: G) -> int {
    h.m["k"] = wipe(h);
    return len(h.m["k"]);
}

fn t_store_nest(h: H, g1: G) -> int {
    h.i.s = wipe(h);
    return len(h.i.s);
}

fn t_store_li(h: H, g1: G) -> int {
    h.li[0].s = wipe(h);
    return len(h.li[0].s);
}

fn t_store_g(h: H, g1: G) -> int {
    g1.h.f = wg(g1);
    return len(g1.h.f);
}

fn t_store_gv(h: H, g1: G) -> int {
    g1.h.v.s = wg(g1);
    return len(g1.h.v.s);
}

fn t_comp(h: H, g1: G) -> int {
    h.f += wipe(h);
    return len(h.f);
}

fn t_compl(h: H, g1: G) -> int {
    h.l[0] += wipe(h);
    return len(h.l[0]);
}

fn t_lit_list(h: H, g1: G) -> int {
    let z = [h.f, wipe(h)];
    return len(z[0]);
}

fn t_lit_struct(h: H, g1: G) -> int {
    let z = V { s: h.f, l: [wipe(h)] };
    return len(z.s);
}

fn t_lit_map(h: H, g1: G) -> int {
    let z: map[str]str = {"a": h.f, "b": wipe(h)};
    return len(z["a"]);
}

fn t_lit_enum(h: H, g1: G) -> int {
    let z = E.Two(h.i, wipe(h));
    return ge(hub(), z);
}

fn t_lit_some(h: H, g1: G) -> int {
    let z = [some(h.f), some(wipe(h))];
    return len(z[0] ?? "");
}

fn t_for(h: H, g1: G) -> int {
    let t = 0;
    for x in h.l {
        wipe(h);
        t += len(x);
    }
    return t;
}

fn t_for_elem(h: H, g1: G) -> int {
    let t = 0;
    for x in h.l {
        h.l[0] = mk();
        h.l[1] = mk();
        t += len(x);
    }
    return t;
}

fn t_for_local(h: H, g1: G) -> int {
    let t = 0;
    let xs = [mk(), mk()];
    for x in xs {
        xs = [mk(), mk()];
        t += len(x);
    }
    return t;
}

fn t_for_lelem(h: H, g1: G) -> int {
    let t = 0;
    let xs = [mk(), mk()];
    for x in xs {
        xs[0] = mk();
        xs[1] = mk();
        t += len(x);
    }
    return t;
}

fn t_for_param(h: H, g1: G) -> int {
    return forp(h, h.l);
}

fn t_iflet(h: H, g1: G) -> int {
    if let s = h.o { wipe(h); return len(s); }  return 0;
}

fn t_iflet_r(h: H, g1: G) -> int {
    if let s = h.r { wipe(h); return len(s); }  return 0;
}

fn t_iflet_gc(h: H, g1: G) -> int {
    if let s = h.oi { wipe(h); return len(s.s); }  return 0;
}

fn t_guard(h: H, g1: G) -> int {
    guard let s = h.o else {
        return 0;
    }
    wipe(h);
    return len(s);
}

fn t_guard_r(h: H, g1: G) -> int {
    guard let s = h.r else |e| {
        return len(e);
    }
    wipe(h);
    return len(s);
}

fn t_guard_e(h: H, g1: G) -> int {
    h.r = err(mk());
    guard let s = h.r else |e| {
        wipe(h);
        return len(e);
    }
    return 0;
}

fn t_coal(h: H, g1: G) -> int {
    let s = h.o ?? wipe(h);
    wipe(h);
    return len(s);
}

fn t_coal_arg(h: H, g1: G) -> int {
    return g(h, h.o ?? "x");
}

fn t_sw(h: H, g1: G) -> int {
    switch h.e {
        case E.Nil {
            return 0;
        }
        case E.Txt(s) {
            return 1;
        }
        case E.Two(i, s) {
            wipe(h);
            return len(i.s) + len(s);
        }
    }
    return 0;
}

fn t_swx(h: H, g1: G) -> int {
    return switch h.e { case E.Nil { 0 } case E.Txt(s) { 1 } case E.Two(i, s) { g(h, s) + len(s) + len(i.s) } };
}

fn t_sw_str(h: H, g1: G) -> int {
    switch h.f {
        case "a" {
            return 0;
        }
        default {
            wipe(h);
            return 1;
        }
    }
}

fn t_letf(h: H, g1: G) -> int {
    let s = h.f;
    wipe(h);
    return len(s);
}

fn t_letv(h: H, g1: G) -> int {
    let s = h.v;
    wipe(h);
    return len(s.s) + len(s.l[0]);
}

fn t_ret(h: H, g1: G) -> int {
    let s = retf(h);
    wipe(h);
    return len(s);
}

fn t_assign(h: H, g1: G) -> int {
    let s = mk();
    s = h.f;
    wipe(h);
    return len(s);
}

fn t_defer(h: H, g1: G) -> int {
    defer show(h.f);
    wipe(h);
    return 1;
}

fn t_spawnj(h: H, g1: G) -> int {
    let j = spawn g2s(h.f, h.l[0]);
    wipe(h);
    return join_wait(j) ?? 0;
}

fn t_param_re(h: H, g1: G) -> int {
    return pre(h.f, h);
}

fn t_localmut(h: H, g1: G) -> int {
    let s = mk();
    let t = s + setm(&mut s);
    return len(t);
}

fn t_localmut2(h: H, g1: G) -> int {
    let s = mk();
    return len(strings.replace(s, "a", setm(&mut s)));
}

fn t_localmut3(h: H, g1: G) -> int {
    let s = mk();
    return two(s, setm(&mut s));
}

fn t_some(h: H, g1: G) -> int {
    let o = some(h.f);
    wipe(h);
    return len(o ?? "");
}

fn t_chan(h: H, g1: G) -> int {
    let c: chan[str] = make_chan(1);
    chan_send(c, h.f);
    wipe(h);
    return len(chan_recv(c) ?? "");
}

fn t_selsend(h: H, g1: G) -> int {
    let c: chan[str] = make_chan(1);
    select {
        case chan_send(c, h.f) {
        }
    }
    wipe(h);
    return len(chan_recv(c) ?? "");
}

fn t_deref(h: H, g1: G) -> int {
    let r = &mut h.f;
    let s = *r;
    wipe(h);
    return len(s);
}

// ---- receivers, loops, switches, stores and references ----

fn t_mutgc(h: H, g1: G) -> int {
    return setp(&mut h) + len(h.f);
}

fn t_mutgc2(h: H, g1: G) -> int {
    let i = In { s: mk() };
    return rin(&i) + rin(&h.i);
}

fn t_mutgcv(h: H, g1: G) -> int {
    let q = h;
    return mg(&mut q);
}

fn t_mutgcarg(h: H, g1: G) -> int {
    let q = h;
    return mg2(&mut q);
}

fn t_mutgcidx(h: H, g1: G) -> int {
    let q = h;
    return mg3(&mut q);
}

fn t_selfref(h: H, g1: G) -> int {
    return h.i.sr(h);
}

fn t_selfref_g(h: H, g1: G) -> int {
    return g1.h.i.srg(g1);
}

fn t_map_loop(h: H, g1: G) -> int {
    let t = 0;
    for k, v in h.m {
        wipe(h);
        t += len(k) + len(v);
    }
    return t;
}

fn t_map_loop2(h: H, g1: G) -> int {
    let t = 0;
    for k, v in h.m {
        del(h.m, k);
        t += len(k) + len(v);
    }
    return t;
}

fn t_map_brk(h: H, g1: G) -> int {
    let t = 0;
    for k, v in h.m {
        wipe(h);
        t += len(k) + len(v);
        if t > 1 {
            break;
        }
    }
    return t;
}

fn t_loop_ret(h: H, g1: G) -> int {
    for x in h.l {
        wipe(h);
        return len(x);
    }
    return 0;
}

fn t_loop_cont(h: H, g1: G) -> int {
    let t = 0;
    for x in h.l {
        wipe(h);
        if len(x) > 100 {
            continue;
        }
        t += len(x);
    }
    return t;
}

fn t_loop_str(h: H, g1: G) -> int {
    let t = 0;
    for c in h.f {
        wipe(h);
        t += c;
    }
    return t;
}

fn t_loop_strf(h: H, g1: G) -> int {
    let t = 0;
    for c in mk() {
        wipe(h);
        t += c;
    }
    return t;
}

fn t_loop_bytes(h: H, g1: G) -> int {
    let t = 0;
    for c in h.b {
        wipe(h);
        t += c;
    }
    return t;
}

fn t_loop_gc(h: H, g1: G) -> int {
    let t = 0;
    for x in h.li {
        wipe(h);
        t += len(x.s);
    }
    return t;
}

fn t_loop_optel(h: H, g1: G) -> int {
    let nn: opt[str] = none;
    let xs: [opt[str]] = [some(mk()), none];
    let t = 0;
    for x in xs {
        xs[0] = nn;
        xs[1] = nn;
        wipe(h);
        t += len(x ?? "zz");
    }
    return t;
}

fn t_loop_valel(h: H, g1: G) -> int {
    let xs = [V { s: mk(), l: [mk()] }];
    let t = 0;
    for x in xs {
        xs[0] = V { s: mk(), l: [] };
        t += len(x.s) + len(x.l[0]);
    }
    return t;
}

fn t_loop_enum(h: H, g1: G) -> int {
    let xs = [E.Txt(mk()), E.Nil];
    let t = 0;
    for x in xs {
        xs[0] = E.Nil;
        t += switch x { case E.Nil { 0 } case E.Txt(s) { len(s) } case E.Two(i, s) { 2 } };
    }
    return t;
}

fn t_loop_pop(h: H, g1: G) -> int {
    let xs = [mk(), mk()];
    let t = 0;
    for x in xs {
        let q = pop(xs);
        let r = pop(xs);
        t += len(x);
    }
    return t;
}

fn t_loop_nest(h: H, g1: G) -> int {
    let t = 0;
    for a in [h.l, h.l] {
        for x in a {
            wipe(h);
            t += len(x);
        }
    }
    return t;
}

fn t_loop_panic(h: H, g1: G) -> int {
    let r = spawn boom(h);
    let q = join_wait(r);
    return 3;
}

fn t_sw_brk(h: H, g1: G) -> int {
    let t = 0;
    while t < 3 {
        switch h.e {
            case E.Two(i, s) {
                wipe(h);
                t += len(s);
                break;
            }
            default {
                t = 9;
            }
        }
        t += 1;
    }
    return t;
}

fn t_sw_ret(h: H, g1: G) -> int {
    switch h.e {
        case E.Two(i, s) {
            wipe(h);
            return len(s) + len(i.s);
        }
        default {
            return 0;
        }
    }
}

fn t_sw_local(h: H, g1: G) -> int {
    let e = E.Txt(mk());
    switch e {
        case E.Txt(s) {
            e = E.Nil;
            return len(s);
        }
        default {
            return 0;
        }
    }
}

fn t_sw_mut(h: H, g1: G) -> int {
    let e = E.Txt(mk());
    switch e {
        case E.Txt(s) {
            sete(&mut e);
            return len(s);
        }
        default {
            return 0;
        }
    }
}

fn t_sync(h: H, g1: G) -> int {
    let a: chan[int] = make_chan(0);
    let b: chan[int] = make_chan(0);
    let j = spawn other(h, a, b);
    let n = waits(h.f, a, b);
    let z = join_wait(j);
    return n;
}

fn t_nestcall(h: H, g1: G) -> int {
    return g(h, id(h, h.f)) + g(h, h.l[len(h.l) - 1]);
}

fn t_deepidx(h: H, g1: G) -> int {
    return len(g1.h.li[wng(g1)].s);
}

fn t_deepstore(h: H, g1: G) -> int {
    g1.h.li[wng(g1)].s = mk();
    return 1;
}

fn t_vstore(h: H, g1: G) -> int {
    let xs = [V { s: mk(), l: [] }];
    g2(xs)[0].s = wipe(h);
    return len(xs[0].s);
}

fn t_mstore(h: H, g1: G) -> int {
    h.m[mapk2(h)] = mk();
    return 1;
}

fn t_bstore(h: H, g1: G) -> int {
    h.b[wn(h)] = 7;
    return 1;
}

fn t_bstore2(h: H, g1: G) -> int {
    h.b[0] = wn(h);
    return 1;
}

fn t_derefarg(h: H, g1: G) -> int {
    return dr(&mut h.v, h);
}

fn t_refparam(h: H, g1: G) -> int {
    return dr(&mut h.v, h) + vv(&mut h.v);
}

fn t_pushret(h: H, g1: G) -> int {
    let q = push(h.l, wipe(h));
    return len(q[2]) + len(q);
}

fn t_pushself(h: H, g1: G) -> int {
    let xs = [mk()];
    let ys = push(push(xs, xs[0]), xs[0]);
    return len(ys);
}

fn t_pushd(h: H, g1: G) -> int {
    push(g1.h.l, wg(g1));
    return len(g1.h.l);
}

fn t_hasm(h: H, g1: G) -> int {
    if has(h.m, wipe(h)) {
        return 1;
    }
    return 0;
}

fn t_delm(h: H, g1: G) -> int {
    del(h.m, wipe(h));
    return len(h.m);
}

fn t_delown(h: H, g1: G) -> int {
    let k = "k";
    del(h.m, h.m[k]);
    return len(h.m);
}

fn t_chansend(h: H, g1: G) -> int {
    let s = S { c: make_chan(2) };
    chan_send(s.c, rs(s));
    return 1;
}

fn t_cmp3(h: H, g1: G) -> int {
    if h.f + "" == h.f + wipe(h) {
        return 1;
    }
    return 0;
}

fn t_concat5(h: H, g1: G) -> int {
    return len(h.f + h.l[0] + wipe(h) + h.f + h.v.s);
}

fn t_structfn(h: H, g1: G) -> int {
    let s = F { f: g };
    return s.f(h, h.f);
}

fn t_callee(h: H, g1: G) -> int {
    let s = [F { f: g }];
    return s[0].f(h, h.f);
}

fn t_param_mut(h: H, g1: G) -> int {
    return pm(h.f);
}

fn t_loop_mut(h: H, g1: G) -> int {
    let xs = [mk()];
    let t = 0;
    for x in xs {
        let y = x;
        setm(&mut y);
        t += len(x);
    }
    return t;
}

fn t_iflet_mut(h: H, g1: G) -> int {
    let o = some(mk());
    if let s = o { o = none; wipe(h); return len(s); }  return 0;
}

fn t_localgc(h: H, g1: G) -> int {
    let i = In { s: mk() };
    return gi2(i, seti(&mut i));
}

fn t_localv(h: H, g1: G) -> int {
    let v = V { s: mk(), l: [mk()] };
    return gv2(v.s, v.setw());
}

fn t_localv2(h: H, g1: G) -> int {
    let v = V { s: mk(), l: [mk()] };
    let r = &mut v;
    return gv2(r.s, r.setw());
}

fn t_genbox(h: H, g1: G) -> int {
    let x = Box { v: mk() };
    return x.both(h);
}

fn t_swval(h: H, g1: G) -> int {
    let s = switch h.n { case 0 { h.f } default { "x" } } + wipe(h);
    return len(s);
}

fn t_coal2(h: H, g1: G) -> int {
    return len((h.o ?? "q") + wipe(h));
}

fn t_slicearg(h: H, g1: G) -> int {
    return gl(h, h.l[0..1]);
}

fn t_retborrow(h: H, g1: G) -> int {
    return len(rb(h));
}

fn t_defer2(h: H, g1: G) -> int {
    defer wipe(h);
    return len(h.f);
}

fn t_selrecv(h: H, g1: G) -> int {
    let s = S { c: make_chan(2) };
    chan_send(s.c, mk());
    select {
        case chan_recv(s.c) {
            rs(s);
            return 1;
        }
    }
    return 0;
}

fn t_spawnarg(h: H, g1: G) -> int {
    let j = spawn g2s(h.f, wipe(h));
    return join_wait(j) ?? 0;
}

fn t_mapkey(h: H, g1: G) -> int {
    let m: map[str]int = {};
    m[h.f] = wn(h);
    return len(m);
}

fn t_mapkey2(h: H, g1: G) -> int {
    let m: map[str]str = {h.f: wipe(h)};
    return len(m);
}

fn t_listlist(h: H, g1: G) -> int {
    let z = [[h.f, wipe(h)], h.l];
    return len(z[0][0]) + len(z[1][0]);
}

fn t_litnest(h: H, g1: G) -> int {
    let z = V { s: h.f, l: [h.l[0], wipe(h)] };
    return len(z.s + z.l[0]);
}

fn t_own1(h: H, g1: G) -> int {
    let v = [h.v, V { s: wipe(h), l: [] }];
    return len(v[0].s);
}

// ---- selects, defers and nesting ----

fn t_sel1(h: H, g1: G) -> int {
    let s = S { c: make_chan(2) };
    chan_send(s.c, mk());
    let d: chan[str] = make_chan(1);
    select {
        case chan_recv(s.c) {
            return 1;
        }
        case chan_send(d, rs(s)) {
            return 1;
        }
    }
    return 0;
}

fn t_sel2(h: H, g1: G) -> int {
    let d: chan[str] = make_chan(1);
    let e: chan[str] = make_chan(1);
    select {
        case chan_send(d, h.f) {
            wipe(h);
            return len(chan_recv(d) ?? "");
        }
        case chan_send(e, wipe(h)) {
            return len(chan_recv(e) ?? "");
        }
    }
    return 0;
}

fn t_selfresh(h: H, g1: G) -> int {
    select {
        case chan_recv(mkc()) {
            return 1;
        }
        case after(1000000) {
            return 2;
        }
    }
    return 0;
}

fn t_selbind(h: H, g1: G) -> int {
    let s = S { c: make_chan(2) };
    chan_send(s.c, h.f);
    select {
        case let x = chan_recv(s.c) {
            wipe(h);
            return len(x ?? "");
        }
    }
    return 0;
}

fn t_dret(h: H, g1: G) -> int {
    return len(dr1(h));
}

fn t_dretv(h: H, g1: G) -> int {
    return len(dr2(h).s);
}

fn t_dretp(h: H, g1: G) -> int {
    return len(dr3(h.f, h));
}

fn t_dretl(h: H, g1: G) -> int {
    return len(dr4(h));
}

fn t_orr(h: H, g1: G) -> int {
    if h.f == "a" || wipe(h) == h.f { return 1; } return 2;
}

fn t_whilec(h: H, g1: G) -> int {
    let n = 0;
    while len(h.f + wipe(h)) > 0 {
        n += 1;
        if n > 3 {
            break;
        }
    }
    return n;
}

fn t_retcall(h: H, g1: G) -> int {
    return rr(h);
}

fn t_nestsw(h: H, g1: G) -> int {
    return switch h.e { case E.Two(i, s) { switch h.e { case E.Two(j, q) { g(h, q) + len(s) + len(i.s) } default { 1 } } } default { 0 } };
}

fn t_mm(h: H, g1: G) -> int {
    let m: map[str][str] = {"a": [mk()]};
    let t = 0;
    for x in m["a"] {
        m["a"] = [mk()];
        t += len(x);
    }
    return t;
}

fn t_ix2(h: H, g1: G) -> int {
    let q = [[mk()], [mk()]];
    return len(q[0][zap(q)]);
}

fn t_optf(h: H, g1: G) -> int {
    return len((h.oi ?? In { s: "zz" }).s + wipe(h));
}

fn t_glet(h: H, g1: G) -> int {
    guard let i = h.oi else {
        return 0;
    }
    return g(h, i.s);
}

fn t_err2(h: H, g1: G) -> int {
    h.r = err(mk());
    return switch h.n { case 0 { g(h, err_of(h.r)) } default { 0 } };
}

fn t_boxgc(h: H, g1: G) -> int {
    let b: gc V = V { s: mk(), l: [] };
    return bx(b, b.s);
}

fn t_mtx(h: H, g1: G) -> int {
    let i = h.i;
    return i.two(h.i.s, h);
}

// ---- changed in place ----

fn t_p_field(h: H, g1: G) -> int {
    return pf(h.v);
}

fn t_p_fieldmut(h: H, g1: G) -> int {
    return pfm(h.v);
}

fn t_p_meth(h: H, g1: G) -> int {
    return pfs(h.v);
}

fn t_p_fieldl(h: H, g1: G) -> int {
    let v = V { s: mk(), l: [mk()] };
    let n = pf(v);
    return n + len(v.s);
}

fn t_p_gcmut(h: H, g1: G) -> int {
    return pgm(h.i);
}

fn t_p_nested(h: H, g1: G) -> int {
    return pn(W { v: h.v });
}

fn t_l_assign(h: H, g1: G) -> int {
    let xs = [mk(), mk()];
    let t = 0;
    for x in xs {
        x = mk() + "q";
        t += len(x);
    }
    return t + len(xs[0]);
}

fn t_l_mut(h: H, g1: G) -> int {
    let xs = [mk(), mk()];
    let t = 0;
    for x in xs {
        let q = setm(&mut x);
        t += len(x);
    }
    return t + len(xs[0]) + len(xs[1]);
}

fn t_l_field(h: H, g1: G) -> int {
    let xs = [h.v];
    let t = 0;
    for x in xs {
        x.s = mk();
        t += len(x.s);
    }
    return t + len(xs[0].s);
}

fn t_l_meth(h: H, g1: G) -> int {
    let xs = [h.v];
    let t = 0;
    for x in xs {
        t += x.setw();
    }
    return t + len(xs[0].s);
}

fn t_l_map(h: H, g1: G) -> int {
    let t = 0;
    for k, v in h.m {
        let q = setm(&mut v);
        let z = setm(&mut k);
        t += len(k) + len(v);
    }
    return t + len(h.m["k"]);
}

fn t_l_brk(h: H, g1: G) -> int {
    let xs = [mk(), mk()];
    let t = 0;
    for i, x in xs {
        let q = setm(&mut x);
        if i == 0 { continue; } t += len(x);
        break;
    }
    return t + len(xs[0]) + len(xs[1]);
}

fn t_l_ret(h: H, g1: G) -> int {
    let xs = [mk(), mk()];
    for x in xs {
        let q = setm(&mut x);
        return len(x) + len(xs[0]);
    }
    return 0;
}

fn t_s_mut(h: H, g1: G) -> int {
    switch h.e {
        case E.Two(i, s) {
            let q = setm(&mut s);
            return len(s) + ge(h, h.e);
        }
        default {
            return 0;
        }
    }
}

fn t_s_assign(h: H, g1: G) -> int {
    switch h.e {
        case E.Two(i, s) {
            s = mk();
        }
        default {
        }
    }
    return ge(h, h.e);
}

fn t_s_brk(h: H, g1: G) -> int {
    while true {
        switch h.e {
            case E.Two(i, s) {
                s = mk();
                break;
            }
            default {
            }
        }
        break;
    }
    return ge(h, h.e);
}

fn t_sx_mut(h: H, g1: G) -> int {
    let n = switch h.e { case E.Two(i, s) { len(setm(&mut s)) } default { 0 } };
    return n + ge(h, h.e);
}

fn t_g_mut(h: H, g1: G) -> int {
    if let s = h.o { let q = setm(&mut s); return len(s) + go(h, h.o); }  return 0;
}

fn t_gl_mut(h: H, g1: G) -> int {
    guard let s = h.o else {
        return 0;
    }
    let q = setm(&mut s);
    return len(s) + go(h, h.o);
}

fn t_e_mut(h: H, g1: G) -> int {
    h.r = err(mk());
    guard let s = h.r else |e| {
        let q = setm(&mut e);
        return len(e) + gr(h, h.r);
    }
    return 0;
}

fn t_if_mut(h: H, g1: G) -> int {
    h.r = err(mk());
    if let s = h.r { return 0; } else |e| {
        let q = setm(&mut e);
        return len(e) + gr(h, h.r);
    }
}

fn t_mapkf(h: H, g1: G) -> int {
    let m: map[str]V = {};
    m[h.f] = V { s: mk(), l: [] };
    m[h.f + ""].s = mk();
    return len(m);
}

fn t_spawn_pm(h: H, g1: G) -> int {
    let j = spawn pm(h.f);
    return (join_wait(j) ?? 0) + len(h.f);
}

fn run(name: str, form: fn(H, G) -> int) {
    let first = form(hub(), G { h: hub(), x: mk() });
    let again = form(hub(), G { h: hub(), x: mk() });
    if first == again {
        println(name + " " + to_str(first));
    } else {
        println(name + " " + to_str(first) + " then " + to_str(again));
    }
}

run("arg_str", t_arg_str);
run("arg_list", t_arg_list);
run("arg_bytes", t_arg_bytes);
run("arg_opt", t_arg_opt);
run("arg_res", t_arg_res);
run("arg_val", t_arg_val);
run("arg_enum", t_arg_enum);
run("arg_map", t_arg_map);
run("arg_gc", t_arg_gc);
run("arg_elem", t_arg_elem);
run("arg_mapv", t_arg_mapv);
run("arg_nest", t_arg_nest);
run("arg_nest2", t_arg_nest2);
run("arg_generic", t_arg_generic);
run("arg_method", t_arg_method);
run("arg_fnval", t_arg_fnval);
run("arg_later", t_arg_later);
run("arg_twoargs", t_arg_twoargs);
run("arg_g", t_arg_g);
run("recv_gc", t_recv_gc);
run("recv_ref", t_recv_ref);
run("recv_refg", t_recv_refg);
run("ref_arg", t_ref_arg);
run("ref_argg", t_ref_argg);
run("refmut_g", t_refmut_g);
run("recv_mut", t_recv_mut);
run("cat", t_cat);
run("cat3", t_cat3);
run("eq", t_eq);
run("lt", t_lt);
run("catb", t_catb);
run("catl", t_catl);
run("eqb", t_eqb);
run("native", t_native);
run("native3", t_native3);
run("push", t_push);
run("index", t_index);
run("indexm", t_indexm);
run("indexb", t_indexb);
run("slice", t_slice);
run("sliceb", t_sliceb);
run("store_elem", t_store_elem);
run("store_idx", t_store_idx);
run("store_map", t_store_map);
run("store_nest", t_store_nest);
run("store_li", t_store_li);
run("store_g", t_store_g);
run("store_gv", t_store_gv);
run("comp", t_comp);
run("compl", t_compl);
run("lit_list", t_lit_list);
run("lit_struct", t_lit_struct);
run("lit_map", t_lit_map);
run("lit_enum", t_lit_enum);
run("lit_some", t_lit_some);
run("for", t_for);
run("for_elem", t_for_elem);
run("for_local", t_for_local);
run("for_lelem", t_for_lelem);
run("for_param", t_for_param);
run("iflet", t_iflet);
run("iflet_r", t_iflet_r);
run("iflet_gc", t_iflet_gc);
run("guard", t_guard);
run("guard_r", t_guard_r);
run("guard_e", t_guard_e);
run("coal", t_coal);
run("coal_arg", t_coal_arg);
run("sw", t_sw);
run("swx", t_swx);
run("sw_str", t_sw_str);
run("letf", t_letf);
run("letv", t_letv);
run("ret", t_ret);
run("assign", t_assign);
run("defer", t_defer);
run("spawnj", t_spawnj);
run("param_re", t_param_re);
run("localmut", t_localmut);
run("localmut2", t_localmut2);
run("localmut3", t_localmut3);
run("some", t_some);
run("chan", t_chan);
run("selsend", t_selsend);
run("deref", t_deref);
run("mutgc", t_mutgc);
run("mutgc2", t_mutgc2);
run("mutgcv", t_mutgcv);
run("mutgcarg", t_mutgcarg);
run("mutgcidx", t_mutgcidx);
run("selfref", t_selfref);
run("selfref_g", t_selfref_g);
run("map_loop", t_map_loop);
run("map_loop2", t_map_loop2);
run("map_brk", t_map_brk);
run("loop_ret", t_loop_ret);
run("loop_cont", t_loop_cont);
run("loop_str", t_loop_str);
run("loop_strf", t_loop_strf);
run("loop_bytes", t_loop_bytes);
run("loop_gc", t_loop_gc);
run("loop_optel", t_loop_optel);
run("loop_valel", t_loop_valel);
run("loop_enum", t_loop_enum);
run("loop_pop", t_loop_pop);
run("loop_nest", t_loop_nest);
run("loop_panic", t_loop_panic);
run("sw_brk", t_sw_brk);
run("sw_ret", t_sw_ret);
run("sw_local", t_sw_local);
run("sw_mut", t_sw_mut);
run("sync", t_sync);
run("nestcall", t_nestcall);
run("deepidx", t_deepidx);
run("deepstore", t_deepstore);
run("vstore", t_vstore);
run("mstore", t_mstore);
run("bstore", t_bstore);
run("bstore2", t_bstore2);
run("derefarg", t_derefarg);
run("refparam", t_refparam);
run("pushret", t_pushret);
run("pushself", t_pushself);
run("pushd", t_pushd);
run("hasm", t_hasm);
run("delm", t_delm);
run("delown", t_delown);
run("chansend", t_chansend);
run("cmp3", t_cmp3);
run("concat5", t_concat5);
run("structfn", t_structfn);
run("callee", t_callee);
run("param_mut", t_param_mut);
run("loop_mut", t_loop_mut);
run("iflet_mut", t_iflet_mut);
run("localgc", t_localgc);
run("localv", t_localv);
run("localv2", t_localv2);
run("genbox", t_genbox);
run("swval", t_swval);
run("coal2", t_coal2);
run("slicearg", t_slicearg);
run("retborrow", t_retborrow);
run("defer2", t_defer2);
run("selrecv", t_selrecv);
run("spawnarg", t_spawnarg);
run("mapkey", t_mapkey);
run("mapkey2", t_mapkey2);
run("listlist", t_listlist);
run("litnest", t_litnest);
run("own1", t_own1);
run("sel1", t_sel1);
run("sel2", t_sel2);
run("selfresh", t_selfresh);
run("selbind", t_selbind);
run("dret", t_dret);
run("dretv", t_dretv);
run("dretp", t_dretp);
run("dretl", t_dretl);
run("orr", t_orr);
run("whilec", t_whilec);
run("retcall", t_retcall);
run("nestsw", t_nestsw);
run("mm", t_mm);
run("ix2", t_ix2);
run("optf", t_optf);
run("glet", t_glet);
run("err2", t_err2);
run("boxgc", t_boxgc);
run("mtx", t_mtx);
run("p_field", t_p_field);
run("p_fieldmut", t_p_fieldmut);
run("p_meth", t_p_meth);
run("p_fieldl", t_p_fieldl);
run("p_gcmut", t_p_gcmut);
run("p_nested", t_p_nested);
run("l_assign", t_l_assign);
run("l_mut", t_l_mut);
run("l_field", t_l_field);
run("l_meth", t_l_meth);
run("l_map", t_l_map);
run("l_brk", t_l_brk);
run("l_ret", t_l_ret);
run("s_mut", t_s_mut);
run("s_assign", t_s_assign);
run("s_brk", t_s_brk);
run("sx_mut", t_sx_mut);
run("g_mut", t_g_mut);
run("gl_mut", t_gl_mut);
run("e_mut", t_e_mut);
run("if_mut", t_if_mut);
run("mapkf", t_mapkf);
run("spawn_pm", t_spawn_pm);
