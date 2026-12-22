// The pg cost claims in README.md: 1M rows of two columns, one 20 MB value,
// and point reads with and without the statement cache.
//   PG_URL=postgres://user:pass@host:port/db  (default: the bench container)
import "pg";
import "proc";
import "runtime";
import "time";

fn dl() -> until { return until_of(time.mono() + 60000000000); }

fn ms(d: duration) -> str { return to_str((d as int) / 1000000); }

let url = proc.getenv("PG_URL") ?? "postgres://postgres:bench@127.0.0.1:55432/postgres";
guard let c = pg.connect(url, dl()) else |e| { panic(e); }
for round in 0..3 {
    let t0 = time.mono();
    guard let rows = pg.query(c, "select g, md5(g::text) from generate_series(1, 1000000) g", [], dl()) else |e| { panic(e); }
    let dt = time.mono() - t0;
    println("1M rows x 2 cols: " + ms(dt) + " ms, rows " + to_str(rows.count) + ", peak RSS MB " + to_str(runtime.stats().rss_peak_bytes / 1048576));
}
for round in 0..3 {
    let t0 = time.mono();
    guard let big = pg.query(c, "select repeat('x', 20000000)", [], dl()) else |e| { panic(e); }
    println("one 20 MB value: " + ms(time.mono() - t0) + " ms");
}
pg.close(c);
