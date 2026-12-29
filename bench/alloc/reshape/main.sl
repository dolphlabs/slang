// Decode a JSON record, change it, encode it again.
import "json";
struct Address { city: str, zip: str }
struct Person { name: str, age: int, email: opt[str], tags: [str], addr: Address }
fn step(s: str) -> int {
    let r: result[Person, str] = json.decode(s);
    guard let p = r else |e| { panic(e); }
    let q = Person { name: p.name + "!", age: p.age + 1, email: p.email, tags: p.tags, addr: p.addr };
    return len(json.encode(q));
}
let s = "{\"name\":\"Ada Lovelace\",\"age\":36,\"email\":\"ada@example.com\",\"tags\":[\"math\",\"code\"],\"addr\":{\"city\":\"London\",\"zip\":\"SW1\"}}";
let i = 0; let sum = 0;
while i < 300000 { sum = sum + step(s); i = i + 1; }
println(to_str(sum));
