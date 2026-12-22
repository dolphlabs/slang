// A program in a directory named "sort" that imports the stdlib's "sort"
// and uses its own types. Both packages wanted the name "sort"; the
// program kept it and the stdlib became "sort_2", so the program's own
// type, written "sort.Row" inside the compiler, resolved through the
// program's import of "sort" and failed: "package 'sort_2' has no type
// 'Row'". A package's name now also avoids the names it imports.
import "sort";

struct Row { id: int, name: str }

fn id_of(r: Row) -> int { return r.id; }

fn sorted(src: [Row]) -> [Row] {
    let work = src[0..len(src)];
    sort.by(work, id_of);
    return work;
}

let rows = [Row { id: 3, name: "c" }, Row { id: 1, name: "a" }, Row { id: 2, name: "b" }];
for r in sorted(rows) {
    println(to_str(r.id) + " " + r.name);
}
