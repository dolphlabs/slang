// Split a line and count its words in a map.
import "strings";
fn count(text: str) -> int {
    let seen: map[str]int = {};
    for w in strings.split(text, " ") {
        let k = strings.trim(strings.to_lower(w));
        if has(seen, k) { seen[k] = seen[k] + 1; } else { seen[k] = 1; }
    }
    let best = 0;
    for k, v in seen { if v > best { best = v; } }
    return best;
}
let text = "The quick brown fox jumps over the lazy dog and The dog sleeps while the fox runs";
let i = 0; let sum = 0;
while i < 200000 { sum = sum + count(text); i = i + 1; }
println(to_str(sum));
