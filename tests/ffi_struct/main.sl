// `extern struct`: C's layout, by value and by pointer, nested, with fixed
// arrays; and the `c` package for what C hands back.

link "slffi";
import "c";
import "geo";

extern struct Mixed { tag: i8, x: float, n: i32, on: bool, s: i16 }
extern struct Pt { x: f32, y: f32 }
extern struct Rect { lo: Pt, hi: Pt }
extern struct Vec3 { v: [f32; 3] }
extern struct Rec {
    name: [u8; 16],
    grid: [[i32; 3]; 2],
    pts: [Pt; 2],
    next: ptr[Rec],
    label: rawptr,
}

extern fn sl_ffi_mixed_size() -> i64;
extern fn sl_ffi_rec_size() -> i64;
extern fn sl_ffi_mixed_next(m: Mixed) -> Mixed;
extern fn sl_ffi_pt_swap(p: Pt) -> Pt;
extern fn sl_ffi_rect_area(r: Rect) -> f32;
blocking extern fn sl_ffi_vec3_twice(v: Vec3, k: f32) -> Vec3;
extern fn sl_ffi_rec_fill(r: ptr[Rec], n: i32);
extern fn sl_ffi_rec_sum(r: ptr[Rec]) -> i32;
extern fn sl_ffi_sum_u8(p: ptr[u8], n: i32) -> i32;
extern fn sl_ffi_new_str(n: i32) -> rawptr;
extern fn sl_ffi_new_bytes(n: i32) -> ptr[u8];

// ---- by value, by the same C function from two packages ----
let m = Mixed { tag: 1, x: 1.25, n: 10, on: false, s: 7 };
println(c.size_of(m) == sl_ffi_mixed_size());
let m2 = sl_ffi_mixed_next(m);
println("${m2.tag} ${m2.x} ${m2.n} ${m2.on} ${m2.s}, was ${m.tag} ${m.x}");
let p = sl_ffi_pt_swap(Pt { x: 1.0, y: 2.0 });
let q = geo.swapped(3.0, 4.0);
println("${p.x} ${p.y} ${q.x} ${q.y}");
println(sl_ffi_rect_area(Rect { lo: Pt { x: 1.0, y: 1.0 }, hi: Pt { x: 4.0, y: 3.0 } }));

// ---- arrays ----
let v: Vec3 = c.zero();
for i in 0..len(v.v) { v.v[i] = ((i as float) + 0.5) as f32; }
v.v[2] = 3.5;
let w = sl_ffi_vec3_twice(v, 2.0);
println("${w.v[0]} ${w.v[1]} ${w.v[2]}, was ${v.v[2]}");
println(sl_ffi_vec3_twice(v, 10.0).v[1]);

let r: Rec = c.zero();
println(c.size_of(r) == sl_ffi_rec_size());
sl_ffi_rec_fill(&mut r, 5);
println(c.str(&mut r.name) ?? "none");
println("${r.grid[0][2]} ${r.grid[1][0]} ${r.pts[1].x} ${r.pts[1].y}");
r.grid[1][2] = 1000;
r.grid[0][0] += r.grid[0][1];
r.pts[0].x = 9.5;
r.pts[1] = Pt { x: r.pts[0].x, y: 0.25 };
println("${r.pts[1].x} ${r.pts[1].y} ${sl_ffi_rec_sum(&mut r)}");
// a full name has no NUL: it ends where the array does
sl_ffi_rec_fill(&mut r, 16);
println(len(c.str(&mut r.name) ?? ""));
println(sl_ffi_sum_u8(&mut r.name, 2));
println(c.str(r.label) ?? "none");
println(c.str(r.next) ?? "none");

// ---- a copy is a copy; in a list, a gc struct and a function ----
let r2 = r;
r2.grid[0][1] = 77;
println("${r.grid[0][1]} ${r2.grid[0][1]}");
let rs: [Rec] = [r, r2];
println(rs[1].grid[0][1]);
gc struct Holder { rec: Rec, tag: str }
let h = Holder { rec: r2, tag: "h" };
h.rec.grid[0][1] = 5;
h.rec.pts[0].y = 6.0;
println("${h.rec.grid[0][1]} ${h.rec.pts[0].y} ${r2.grid[0][1]}");
fn bump(x: &mut Rec, by: i32) { x.grid[0][0] = x.grid[0][0] + by; }
bump(&mut r, 3);
bump(&mut h.rec, 4);
println("${r.grid[0][0]} ${h.rec.grid[0][0]}");
fn made(n: i32) -> Rec {
    let x: Rec = c.zero();
    x.grid[1][1] = n;
    return x;
}
println(made(42).grid[1][1]);
println(inspect(w));

// ---- linked through a pointer, and C's own memory ----
r2.next = &mut r;
println(sl_ffi_rec_sum(&mut r2) == sl_ffi_rec_sum(&mut r) + 77 + 140);
let node: ptr[Rec] = c.alloc();
unsafe {
    (*node).grid[1][1] = 11;
    println((*node).grid[1][1]);
}
println(sl_ffi_rec_sum(node));
c.free(node);
println(c.take_str(sl_ffi_new_str(4)) ?? "none");
println(c.take_str(nullptr) ?? "none");
let mem = sl_ffi_new_bytes(6);
let bs = c.bytes(mem, 6);
unsafe { println(*(mem + 3)); }
c.free(mem);
println("${len(bs)} ${bs[5]}");
println(len(c.bytes(nullptr, 0)));

// ---- each index is checked ----
fn past(i: int) -> i32 {
    let x: Rec = c.zero();
    return x.grid[1][i];
}
fn store_past(i: int) -> i32 {
    let x: Rec = c.zero();
    x.grid[i][0] = 1;
    return 0;
}
println(join_wait(spawn past(3)) ?? -1);
println(join_wait(spawn past(-1)) ?? -1);
println(join_wait(spawn store_past(2)) ?? -1);
