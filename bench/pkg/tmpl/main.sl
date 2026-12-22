import "template";
import "time";

gc struct Row { id: int, name: str, email: str, city: str, amount: str }
gc struct Page { title: str, rows: [Row] }

let src = "<html><head><title>{{ .title }}</title></head><body><h1>{{ .title }}</h1><table>{{ range .rows }}<tr><td>{{ .id }}</td><td><a href=\"/users/{{ .id }}\">{{ .name }}</a></td><td><a href=\"mailto:{{ .email }}\">{{ .email }}</a></td><td>{{ .city }}</td><td>{{ .amount }}</td><td><a href=\"/orders?user={{ .name }}\">orders</a></td></tr>{{ end }}</table></body></html>";
guard let t = template.parse("page", src) else |e| { panic(e); }
let rows: [Row] = [];
for i in 0..100 {
    push(rows, Row { id: i, name: "User <" + to_str(i) + "> & co", email: "user" + to_str(i) + "@example.com",
                     city: "City \"" + to_str(i % 7) + "\"", amount: to_str(i * 37 % 1000) + ".50" });
}
let page = Page { title: "Orders & Users", rows: rows };
guard let first = template.render(t, page) else |e| { panic(e); }
println("bytes " + to_str(len(first)));
let n = 2000;
for round in 0..5 {
    let t0 = time.mono();
    for i in 0..n {
        guard let h = template.render(t, page) else |e| { panic(e); }
    }
    println("slang render us " + to_str((time.mono() - t0) as int / n / 1000));
}
