// Render an HTML template over a list of five items.
import "template";
gc struct Item { name: str, url: str, price: int }
gc struct Page { title: str, items: [Item], user: str }
let r = template.parse("page", "<h1>{{ .title }}</h1><ul>{{ range $i, $it := .items }}<li><a href=\"{{ $it.url }}\">{{ add $i 1 }}. {{ $it.name }}</a></li>{{ end }}</ul><p>{{ .user }}</p>");
guard let t = r else |e| { panic(e); }
let i = 0; let sum = 0;
while i < 30000 {
    let items: [Item] = [];
    let j = 0;
    while j < 5 { push(items, Item { name: "item <" + to_str(j) + ">", url: "/i/" + to_str(j), price: j }); j = j + 1; }
    let page = Page { title: "Shop " + to_str(i), items: items, user: "Ada & Co" };
    let h = template.render(t, page);
    guard let html = h else |e| { panic(e); }
    sum = sum + len(html);
    i = i + 1;
}
println(to_str(sum));
