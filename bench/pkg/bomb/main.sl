import "fs";
import "compress";
import "runtime";

guard let fd = fs.open("data/bomb.gz") else |e| { panic(e); }
guard let gz = fs.read(fd, 1048576) else |e| { panic(e); }
fs.close(fd);
let base = runtime.stats().rss_peak_bytes;
let r = compress.gunzip(gz, 1048576);
let s = runtime.stats();
guard let out = r else |e| {
    println("refused: " + e);
    println("peak KB " + to_str(s.rss_peak_bytes / 1024) + " baseline KB " + to_str(base / 1024));
    exit(0);
}
println("decompressed " + to_str(len(out)));
