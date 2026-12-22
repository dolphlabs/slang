// The mysql cost claims in README.md: 100,000 rows of three columns, a
// point query, and a bare ping.
//   MYSQL_URL=mysql://user:pass@host:port/db  (default: the bench container)
import "mysql";
import "proc";
import "time";

fn dl() -> until { return until_of(time.mono() + 60000000000); }

let url = proc.getenv("MYSQL_URL") ?? "mysql://root:bench@127.0.0.1:53306/bench?allow_public_key_retrieval=true";
guard let c = mysql.connect(url, dl()) else |e| { panic(e); }
guard let _d = mysql.query(c, "DROP TABLE IF EXISTS items", [], dl()) else |e| { panic(e); }
guard let _t = mysql.query(c, "CREATE TABLE items (id INT PRIMARY KEY, name VARCHAR(40), price INT)", [], dl()) else |e| { panic(e); }
let batch = 1000;
for b in 0..100 {
    let sql = "INSERT INTO items VALUES ";
    for i in 0..batch {
        let id = b * batch + i;
        if i > 0 { sql = sql + ","; }
        sql = sql + "(" + to_str(id) + ",'item " + to_str(id) + "'," + to_str(id % 997) + ")";
    }
    guard let _i = mysql.query(c, sql, [], dl()) else |e| { panic(e); }
}
for round in 0..3 {
    let t0 = time.mono();
    guard let rows = mysql.query(c, "SELECT id, name, price FROM items", [], dl()) else |e| { panic(e); }
    println("100,000 rows x 3 cols: " + to_str(((time.mono() - t0) as int) / 1000000) + " ms, rows " + to_str(rows.count));
}
let n = 2000;
let t1 = time.mono();
for i in 0..n {
    guard let _r = mysql.query(c, "SELECT name FROM items WHERE id = ?", [mysql.arg_int(i * 37 % 100000)], dl()) else |e| { panic(e); }
}
println("point query: " + to_str(((time.mono() - t1) as int) / n / 1000) + " us");
let t2 = time.mono();
for i in 0..n {
    guard let _p = mysql.ping(c, dl()) else |e| { panic(e); }
}
println("ping: " + to_str(((time.mono() - t2) as int) / n / 1000) + " us");
mysql.close(c);
