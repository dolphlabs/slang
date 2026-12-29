// Decode an order, build a JSON reply: one request of a small API, no socket.
import "http";
import "json";
import "strings";
struct Order { id: int, sku: str, qty: int, note: opt[str] }
struct Reply { id: int, sku: str, total: int, tags: [str] }
fn handle(req: http.Request) -> http.Response {
    if req.path != "/orders" { return http.not_found(); }
    let r: result[Order, str] = json.decode(req.body);
    guard let o = r else |e| { return http.text_response(400, "Bad Request", "text/plain", "bad order: " + e); }
    let sku = strings.to_lower(strings.trim(o.sku));
    let parts = strings.split(sku, "-");
    let out = Reply { id: o.id, sku: sku, total: o.qty * 250, tags: parts };
    return http.ok_json(json.encode(out));
}
let body = b"{\"id\":7,\"sku\":\" AB-12-XL \",\"qty\":3,\"note\":null}";
let i = 0; let sum = 0;
while i < 200000 {
    let q = http.Request { method: "POST", path: "/orders", version: "HTTP/1.1", raw_headers: b"", body: body };
    let r = handle(q);
    sum = sum + len(r.body);
    i = i + 1;
}
println(to_str(sum));
