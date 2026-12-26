// Places inside a C struct: through methods, references, C pointers and
// containers. Each index is evaluated once, left to right.
import "c";
extern struct In { a: [u8; 4], n: i32 }
extern struct A { ins: [In; 2], p: ptr[In], k: int }
impl A { fn sum(self: &A) -> int { return (self.ins[0].a[1] as int) + (self.ins[1].n as int); }
  fn set(self: &mut A, i: int, v: u8) { self.ins[i].a[1] = v; self.k += 1; } }
let a: A = c.zero();
a.set(0, 9 as u8); a.ins[1].n = 30 as i32;
println("${a.sum()} ${a.k}");
let q: ptr[A] = c.alloc();
unsafe { q.k = 5; q.ins[1].a[3] = 200 as u8; println("${q.k} ${q.ins[1].a[3]} ${q.sum()}"); q.p = &mut a.ins[1]; println(q.p.n); q.p.n = 31 as i32; }
println(a.ins[1].n);
c.free(q);
fn idx(k: int) -> int { println("idx ${k}"); return k; }
a.ins[idx(1)].a[idx(2)] = (idx(3) as u8);
println(a.ins[1].a[2]);
fn gen[T](x: T) -> T { return x; }
println(gen(a).ins[1].a[2]);
let o: opt[A] = some(a);
guard let oo = o else { exit(1); }
println(oo.ins[1].a[2]);
let mm: map[str]A = {"k": a};
println(mm["k"].ins[1].a[2]);
let ch: chan[A] = make_chan(1);
chan_send(ch, a); guard let got = chan_recv(ch) else { exit(1); } println(got.ins[1].n);
