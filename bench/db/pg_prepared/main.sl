// Point reads, for the statement-cache claim: run once with the default
// url and once with statement_cache_capacity=0, reading the database's own
// CPU (its container's cgroup) around each run.
import "pg";
import "proc";
import "time";

fn dl() -> until { return until_of(time.mono() + 60000000000); }

let url = proc.getenv("PG_URL") ?? "postgres://postgres:bench@127.0.0.1:55432/postgres";
guard let c = pg.connect(url, dl()) else |e| { panic(e); }
if (proc.getenv("SETUP") ?? "") == "1" {
    guard let _d = pg.query(c, "drop table if exists pt", [], dl()) else |e| { panic(e); }
    guard let _t = pg.query(c, "create table pt as select g as id, md5(g::text) as v from generate_series(1, 100000) g", [], dl()) else |e| { panic(e); }
    guard let _k = pg.query(c, "alter table pt add primary key (id)", [], dl()) else |e| { panic(e); }
    println("setup done");
    exit(0);
}
let n = 20000;
let t0 = time.mono();
for i in 0..n {
    guard let _r = pg.query(c, "select v from pt where id = $1", [pg.arg_int(i * 37 % 100000 + 1)], dl()) else |e| { panic(e); }
}
println(to_str(n) + " point reads: " + to_str(((time.mono() - t0) as int) / n / 1000) + " us each");
pg.close(c);
