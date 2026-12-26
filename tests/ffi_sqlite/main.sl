// SQLite through its own C API, with slang functions it calls back: a row
// at a time, inside a query, and to sort by.

include "sqlite3.h";
link "sqlite3";
import "c";
import "strings";

extern fn sqlite3_open(path: str, db: ptr[rawptr]) -> i32;
extern fn sqlite3_close(db: rawptr) -> i32;
extern fn sqlite3_errmsg(db: rawptr) -> str;
extern fn sqlite3_exec(db: rawptr, sql: str,
                       row: extern fn(rawptr, i32, ptr[rawptr], ptr[rawptr]) -> i32,
                       ctx: rawptr, err: rawptr) -> i32;
extern fn sqlite3_create_function(
    db: rawptr, name: str, nargs: i32, enc: i32, ctx: rawptr,
    f: extern fn(rawptr, i32, ptr[rawptr]),
    step: extern fn(rawptr, i32, ptr[rawptr]), last: extern fn(rawptr)) -> i32;
extern fn sqlite3_create_collation(
    db: rawptr, name: str, enc: i32, ctx: rawptr,
    cmp: extern fn(rawptr, i32, rawptr, i32, rawptr) -> i32) -> i32;
extern fn sqlite3_value_text(v: rawptr) -> rawptr;
extern fn sqlite3_result_int64(ctx: rawptr, v: i64);

fn exec(db: rawptr, sql: str, rows: [str]) -> result[int, str] {
    let h = c.hold(rows);
    defer c.drop(h);
    if sqlite3_exec(db, sql, on_row, h, nullptr) != 0 {
        return err(sqlite3_errmsg(db));
    }
    return ok(len(rows));
}

fn on_row(ctx: rawptr, n: i32, vals: ptr[rawptr], cols: ptr[rawptr]) -> i32 {
    let rows: [str] = c.get(ctx);
    let row = "";
    for i in 0..(n as int) {
        unsafe {
            let name = c.str(*(cols + i)) ?? "?";
            row = row + name + "=" + (c.str(*(vals + i)) ?? "NULL") + " ";
        }
    }
    push(rows, strings.trim(row));
    return 0;
}

// words(text): how many words are in it
fn words(ctx: rawptr, n: i32, args: ptr[rawptr]) {
    unsafe {
        let text = c.str(sqlite3_value_text(*args)) ?? "";
        sqlite3_result_int64(ctx, len(strings.split(text, " ")) as i64);
    }
}

// shortest first, then by the text
fn by_length(ctx: rawptr, an: i32, a: rawptr, bn: i32, b: rawptr) -> i32 {
    if an != bn { return an - bn; }
    let x = to_str(c.bytes(a, an as int));
    let y = to_str(c.bytes(b, bn as int));
    if x < y { return -1; }
    if x > y { return 1; }
    return 0;
}

let db: rawptr = nullptr;
if sqlite3_open(":memory:", &mut db) != 0 { panic("cannot open"); }
sqlite3_create_function(db, "words", 1, 1, nullptr, words, nullptr, nullptr);
sqlite3_create_collation(db, "by_length", 1, nullptr, by_length);

fn show(db: rawptr, sql: str) {
    let rows: [str] = [];
    let r = exec(db, sql, rows);
    for row in rows { println(row); }
    guard let n = r else let e = err_of(r) { println("error: " + e); return; }
}
show(db, "create table notes (body text)");
show(db, "insert into notes values ('buy milk'), ('call the bank today'), ('rest'), ('ride'), (null)");
show(db, "select body, words(body) as n from notes where body is not null order by body collate by_length");
show(db, "select body from notes where body is null");
show(db, "select nothing from notes");
sqlite3_close(db);
