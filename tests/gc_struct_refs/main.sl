// References into a gc struct: the variable that names the object keeps it
// while they are in use, and a call keeps what it is given.
struct P { x: int, name: str }
gc struct Kid { v: P }
gc struct Hub { p: P, kid: Kid }

fn mk(i: int) -> Hub {
    return Hub { p: P { x: i, name: "p" + i }, kid: Kid { v: P { x: i, name: "k" + i } } };
}
gc struct Outer { hub: Hub }
struct View { r: &P }

impl Hub {
    fn get(self: &Hub) -> &P { return &self.p; }
    fn again(self: &Hub) -> &P { return self.get(); }
    fn edit(self: &mut Hub) -> &mut P { return &mut self.p; }
    fn show_after(self: &Hub, o: Outer) {
        let r = &self.p;
        swap(o);
        show(r);
    }
}

fn show(r: &P) { println(r.name + " " + r.x); }
fn same(r: &P) -> &P { return r; }
fn of_hub(h: Hub) -> &P { return &h.p; }
fn of_ref(h: &Hub) -> &P {
    let r = &h.p;
    return r;
}
fn view(h: Hub) -> View { return View { r: &h.p }; }

// drops the hub o had, and reuses its memory
fn swap(o: Outer) {
    o.hub = mk(60);
    let i = 0;
    while i < 20 {
        let t = mk(i);
        i = i + 1;
    }
}
fn show_after(h: &Hub, o: Outer) {
    let r = &h.p;
    swap(o);
    show(r);
}
fn replace(h: &mut Hub) {
    let old = *h;
    let r = &old.p;
    *h = mk(50);
    show(r);
}

let h = mk(1);
let r = &h.p;
h.kid = Kid { v: P { x: 9, name: "other" } }; // not what r points into
show(r);
r = same(r);
show(r);
h = mk(2); // r is not used again
show(of_hub(h));
show(of_ref(&h));
show(h.again());
h.edit().x = 20;
show(&h.p);

// a field or an element, through a variable of its own
let kid = h.kid;
let kr = &kid.v;
h.kid = Kid { v: P { x: 3, name: "new" } };
show(kr);
show(&h.kid.v);
let hs = [mk(4), mk(5)];
let first = hs[0];
let fr = &first.p;
hs[0] = mk(6);
show(fr);
for e in hs {
    let er = &e.p;
    show(er);
}

// lent out of a field that the call replaces
let o = Outer { hub: mk(7) };
show_after(&o.hub, o);
o.hub = mk(8);
o.hub.show_after(o);
replace(&mut h);
show(&h.p);

let v = view(h);
show(v.r);
h = mk(10);
v = view(h);
show(v.r);

// another variable of the same name is not the one borrowed
let hr = &h.p;
if true {
    let h = mk(11);
    h = mk(12);
    show(&h.p);
}
show(hr);

// a field read off the result is the object's, not a temporary
println(of_hub(h).name);
let n = same(&h.p).name;
h = mk(13);
println(n);
