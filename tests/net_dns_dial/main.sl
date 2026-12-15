import "builder";
import "dns";
import "fs";
import "net";
import "os";
import "strings";
import "time";

fn die(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn in_ms(n: int) -> until {
    return until_of(time.mono() + n * 1000000);
}

fn soon() -> until {
    return in_ms(5000);
}

fn elapsed_ms(t0: duration) -> int {
    return ((time.mono() - t0) as int) / 1000000;
}

fn rec(name: str, rtype: int, ttl: int, value: str) -> dns.Record {
    return dns.Record {
        name: name, rtype: rtype, ttl: ttl, value: value,
        priority: 0, weight: 0, port: 0
    };
}

// ---- Programmable UDP + TCP fake DNS server ------------------------------

gc struct FakeDns {
    mu: mutex,
    udp: i32,
    tcp: i32,
    port: int,
    zone: map[str][dns.Record],
    nx: map[str]bool,
    soa: opt[dns.Record],
    silent: bool,
    truncate: bool,
    slow_aaaa_ms: int,
    queries: int,
    tcp_queries: int,
    stop: bool,
}

fn zkey(rtype: int, name: str) -> str {
    return to_str(rtype) + " " + name;
}

fn add_rec(f: FakeDns, r: dns.Record) {
    mutex_lock(f.mu);
    let k = zkey(r.rtype, r.name);
    if !has(f.zone, k) {
        let fresh: [dns.Record] = [];
        f.zone[k] = fresh;
    }
    push(f.zone[k], r);
    mutex_unlock(f.mu);
}

fn make_reply(f: FakeDns, q: dns.Message, over_tcp: bool) -> dns.Message {
    mutex_lock(f.mu);
    f.queries = f.queries + 1;
    if over_tcp {
        f.tcp_queries = f.tcp_queries + 1;
    }
    let m = dns.Message {
        id: q.id, response: true, authoritative: true, truncated: false,
        recursion_desired: q.recursion_desired, recursion_available: true,
        rcode: dns.NOERROR, questions: q.questions, answers: [],
        authority: [], additional: []
    };
    let qn = q.questions[0];
    let k = zkey(qn.qtype, qn.name);
    if has(f.zone, k) {
        for r in f.zone[k] {
            push(m.answers, r);
        }
    } else if has(f.nx, qn.name) {
        m.rcode = dns.NXDOMAIN;
    }
    if len(m.answers) == 0 {
        if let s = f.soa {
            push(m.authority, s);
        }
    }
    if f.truncate && !over_tcp {
        m.truncated = true;
        let empty: [dns.Record] = [];
        m.answers = empty;
    }
    mutex_unlock(f.mu);
    return m;
}

fn udp_reply_delayed(f: FakeDns, pkt: bytes, from: bytes) {
    let mr = dns.decode(pkt);
    guard let q = mr else { return; }
    if len(q.questions) != 1 { return; }
    // Handle optional slow AAAA outside mutex so A answers are never blocked.
    mutex_lock(f.mu);
    let silent = f.silent;
    let slow_ms = f.slow_aaaa_ms;
    mutex_unlock(f.mu);
    if silent { return; }
    if q.questions[0].qtype == dns.AAAA && slow_ms > 0 {
        time.sleep(slow_ms * 1000000);
    }
    mutex_lock(f.mu);
    let stopped = f.stop;
    mutex_unlock(f.mu);
    if stopped { return; }
    let rep = make_reply(f, q, false);
    if let enc = dns.encode(rep) {
        let _s = net.send_to(f.udp, enc, from);
    }
}

fn serve_udp(f: FakeDns) {
    while true {
        let rr = net.recv_from(f.udp, 65535);
        guard let pair = rr else { return; }
        mutex_lock(f.mu);
        let stopped = f.stop;
        mutex_unlock(f.mu);
        if stopped { return; }
        spawn udp_reply_delayed(f, pair[0], pair[1]);
    }
}

fn get16(b: bytes, at: int) -> int {
    return ((b[at] as int) << 8) | (b[at + 1] as int);
}

fn put16(b: builder.Bytes, v: int) {
    b.write_byte((v >> 8) & 255);
    b.write_byte(v & 255);
}

fn serve_tcp_conn(f: FakeDns, cfd: i32) {
    let buf = b"";
    while len(buf) < 2 {
        let rr = net.recv_until(cfd, 4096, soon());
        guard let more = rr else { net.close(cfd); return; }
        if len(more) == 0 { net.close(cfd); return; }
        buf = buf + more;
    }
    let want = get16(buf, 0);
    while len(buf) < want + 2 {
        let rr = net.recv_until(cfd, 4096, soon());
        guard let more = rr else { net.close(cfd); return; }
        if len(more) == 0 { net.close(cfd); return; }
        buf = buf + more;
    }
    if let q = dns.decode(buf[2..want + 2]) {
        if let enc = dns.encode(make_reply(f, q, true)) {
            let out = builder.new_bytes();
            put16(out, len(enc));
            out.write(enc);
            let _s = net.send_until(cfd, out.finish(), soon());
        }
    }
    net.close(cfd);
}

fn serve_tcp(f: FakeDns) {
    while true {
        let ar = net.accept(f.tcp);
        guard let cfd = ar else { return; }
        mutex_lock(f.mu);
        let stopped = f.stop;
        mutex_unlock(f.mu);
        if stopped {
            net.close(cfd);
            return;
        }
        spawn serve_tcp_conn(f, cfd);
    }
}

fn start_fake_dns() -> FakeDns {
    let ufd = -1 as i32;
    let lfd = -1 as i32;
    let port = 0;
    let last_err = "";
    for _attempt in 0..32 {
        let ur = net.udp_bind("127.0.0.1", 0);
        guard let cand_u = ur else let e = err_of(ur) {
            last_err = "udp_bind: " + e;
            continue;
        }
        let cand_p = net.port(cand_u) ?? 0;
        let lr = net.listen_with("127.0.0.1", cand_p, "");
        if let cand_l = lr {
            ufd = cand_u;
            lfd = cand_l;
            port = cand_p;
            break;
        } else {
            last_err = "listen tcp dns: " + err_of(lr);
            net.close(cand_u);
        }
    }
    if ufd < 0 || lfd < 0 {
        die(last_err);
        exit(1);
    }
    let f = FakeDns {
        mu: make_mutex(), udp: ufd, tcp: lfd, port: port,
        zone: {}, nx: {}, soa: none,
        silent: false, truncate: false, slow_aaaa_ms: 0,
        queries: 0, tcp_queries: 0, stop: false
    };
    spawn serve_udp(f);
    spawn serve_tcp(f);
    return f;
}

fn stop_fake_dns(f: FakeDns) {
    mutex_lock(f.mu);
    f.stop = true;
    mutex_unlock(f.mu);
    net.close(f.udp);
    net.close(f.tcp);
}

fn dns_queries(f: FakeDns) -> int {
    mutex_lock(f.mu);
    let n = f.queries;
    mutex_unlock(f.mu);
    return n;
}

fn dns_tcp_queries(f: FakeDns) -> int {
    mutex_lock(f.mu);
    let n = f.tcp_queries;
    mutex_unlock(f.mu);
    return n;
}

// ---- TCP echo listener & UDP echo listener -------------------------------

fn accept_echo_loop(lfd: i32) {
    while true {
        let ar = net.accept(lfd);
        guard let cfd = ar else { return; }
        let _s = net.send(cfd, b"pong");
        net.close(cfd);
    }
}

fn accept_tls_once(lfd: i32, sctx: rawptr) {
    let ar = net.tls_accept(lfd, sctx);
    guard let ssl = ar else { return; }
    let _r = net.tls_recv_until(ssl, 32, in_ms(1000));
    net.tls_close(ssl);
}

fn dial_silent_task(port: int, ch: chan[str]) {
    let t0 = time.mono();
    let dr = net.dial_until("blackhole.hang.test", port, in_ms(120));
    let ms = elapsed_ms(t0);
    if let fd = dr {
        net.close(fd);
        chan_send(ch, "unexpected connect");
        return;
    } else let e = err_of(dr) {
        if e != "timeout" || ms > 1000 {
            chan_send(ch, "bad: " + e + " (" + to_str(ms) + "ms)");
            return;
        }
        chan_send(ch, "ok");
    }
}

fn run() {
    let lr = net.listen_with("127.0.0.1", 0, "");
    guard let echo_lfd = lr else let e = err_of(lr) { die("listen: " + e); }
    let echo_port = net.port(echo_lfd) ?? 0;
    spawn accept_echo_loop(echo_lfd);

    // Use a deterministic resolv.conf (no search domains from the host OS)
    // alongside SLANG_DNS_SERVER.
    let rpath = "/tmp/sl_net_dns_resolv_" + to_str(os.pid()) + ".conf";
    let rfr = fs.create(rpath);
    guard let rfd_w = rfr else let e = err_of(rfr) { die("fs.create resolv: " + e); }
    let _rw = fs.write(rfd_w as int, b"nameserver 127.0.0.1\noptions timeout:1 attempts:2\n");
    let _rc = fs.close(rfd_w as int);
    let _er = os.setenv("SLANG_RESOLV_CONF", rpath);

    // 1. Deadline cancellation + concurrent dial without thread starvation.
    let quiet = start_fake_dns();
    quiet.silent = true;
    let _e1 = os.setenv("SLANG_DNS_SERVER", "127.0.0.1:" + to_str(quiet.port));
    let ch: chan[str] = make_chan(6);
    let t_hol = time.mono();
    for _ in 0..6 {
        spawn dial_silent_task(echo_port, ch);
    }
    for _ in 0..6 {
        let res = chan_recv(ch) ?? "closed";
        if res != "ok" { die("silent deadline: " + res); }
    }
    if elapsed_ms(t_hol) > 1500 {
        die("concurrent silent lookups stalled: " + to_str(elapsed_ms(t_hol)) + "ms");
    }
    stop_fake_dns(quiet);
    println("1 deadline cancellation ok");

    // 2. UDP truncation -> TCP fallback.
    let f = start_fake_dns();
    add_rec(f, rec("trunc.example.test", dns.A, 60, "127.0.0.1"));
    f.truncate = true;
    let _e2 = os.setenv("SLANG_DNS_SERVER", "127.0.0.1:" + to_str(f.port));
    let tr = net.dial_until("trunc.example.test", echo_port, soon());
    guard let tfd = tr else let e = err_of(tr) { die("trunc dial: " + e); }
    if (net.recv_until(tfd, 16, soon()) ?? b"") != b"pong" { die("trunc payload"); }
    net.close(tfd);
    if dns_tcp_queries(f) < 1 { die("expected tcp fallback"); }
    f.truncate = false;
    println("2 tcp fallback ok");

    // 3. TTL positive cache + RFC 2308 SOA negative cache.
    add_rec(f, rec("cached.example.test", dns.A, 60, "127.0.0.1"));
    f.soa = some(rec("example.test", dns.SOA, 60, "ns1.example.test"));
    f.nx["missing.example.test"] = true;
    let d1 = net.dial_until("cached.example.test", echo_port, soon());
    guard let cfd1 = d1 else let e = err_of(d1) { die("cache 1: " + e); }
    net.close(cfd1);
    let q_after_first = dns_queries(f);
    let d2 = net.dial_until("cached.example.test", echo_port, soon());
    guard let cfd2 = d2 else let e = err_of(d2) { die("cache 2: " + e); }
    net.close(cfd2);
    if dns_queries(f) != q_after_first {
        die("positive cache miss: before=" + to_str(q_after_first) +
            " after=" + to_str(dns_queries(f)));
    }
    let dn1 = net.dial_until("missing.example.test", echo_port, soon());
    if let bad1 = dn1 { net.close(bad1); die("nxdomain connected"); } else let en1 = err_of(dn1) {
        if en1 != "no such host" { die("nxdomain 1: " + en1); }
    }
    let q_after_nx1 = dns_queries(f);
    let dn2 = net.dial_until("missing.example.test", echo_port, soon());
    if let bad2 = dn2 { net.close(bad2); die("nxdomain 2 connected"); } else let en2 = err_of(dn2) {
        if en2 != "no such host" { die("nxdomain 2: " + en2); }
    }
    if dns_queries(f) != q_after_nx1 {
        die("negative cache miss: before=" + to_str(q_after_nx1) +
            " after=" + to_str(dns_queries(f)));
    }
    println("3 positive and negative cache ok");

    // 4. RFC 8305 slow AAAA (1500 ms) + fast A (127.0.0.1) connects after ~50 ms
    //    resolution delay, never waiting 1500 ms for AAAA.
    add_rec(f, rec("slow6.example.test", dns.AAAA, 60, "::1"));
    add_rec(f, rec("slow6.example.test", dns.A, 60, "127.0.0.1"));
    mutex_lock(f.mu);
    f.slow_aaaa_ms = 1500;
    mutex_unlock(f.mu);
    let t_slow = time.mono();
    let ds = net.dial_until("slow6.example.test", echo_port, soon());
    let slow_ms = elapsed_ms(t_slow);
    guard let sfd = ds else let e = err_of(ds) { die("slow6 dial: " + e); }
    if (net.recv_until(sfd, 16, soon()) ?? b"") != b"pong" { die("slow6 payload"); }
    net.close(sfd);
    if slow_ms < 35 || slow_ms > 750 {
        die("slow AAAA timing unexpected: " + to_str(slow_ms) + "ms");
    }
    mutex_lock(f.mu);
    f.slow_aaaa_ms = 0;
    mutex_unlock(f.mu);
    println("4 happy eyeballs slow aaaa ok");

    // 5. RFC 8305 blackholed primary IP (10.255.255.1) + fallback 127.0.0.1.
    add_rec(f, rec("failover.example.test", dns.A, 60, "10.255.255.1"));
    add_rec(f, rec("failover.example.test", dns.A, 60, "127.0.0.1"));
    let t_fo = time.mono();
    let dfo = net.dial_until("failover.example.test", echo_port, soon());
    let fo_ms = elapsed_ms(t_fo);
    guard let fofd = dfo else let e = err_of(dfo) { die("failover dial: " + e); }
    if (net.recv_until(fofd, 16, soon()) ?? b"") != b"pong" { die("failover payload"); }
    net.close(fofd);
    if fo_ms > 1500 {
        die("failover took too long: " + to_str(fo_ms) + "ms");
    }
    println("5 happy eyeballs failover ok");

    // 6. net.tls_dial_until + link_dial + net.udp_dial + SLANG_HOSTS + SLANG_NET_DNS=os fallback.
    let sr_ctx = net.tls_server_ctx("tests/tls/cert.pem", "tests/tls/key.pem");
    guard let sctx = sr_ctx else let e = err_of(sr_ctx) { die("tls_server_ctx: " + e); }
    let cr = net.tls_client_ctx("tests/tls/cert.pem");
    guard let tctx = cr else let e = err_of(cr) { die("tls_client_ctx: " + e); }
    let tls_lr = net.listen_with("127.0.0.1", 0, "");
    guard let tls_lfd = tls_lr else { die("tls listen"); }
    let tls_port = net.port(tls_lfd) ?? 0;
    spawn accept_tls_once(tls_lfd, sctx);
    let t_tls = time.mono();
    let tdr = net.tls_dial_until("failover.example.test", tls_port, tctx, soon());
    if let ssl = tdr { net.tls_close(ssl); die("tls wrong host succeeded"); } else let te = err_of(tdr) {
        if elapsed_ms(t_tls) > 1500 || te == "timeout" {
            die("tls happy eyeballs failover: " + te + " (" + to_str(elapsed_ms(t_tls)) + "ms)");
        }
    }
    net.close(tls_lfd);

    let lk = link_dial("cached.example.test", echo_port, soon());
    guard let _lkfd = lk else { die("link_dial failed"); }

    let ud = net.udp_dial("cached.example.test", echo_port, soon());
    guard let udfd = ud else let e = err_of(ud) { die("udp_dial: " + e); }
    net.close(udfd);

    let hpath = "/tmp/sl_net_dns_hosts_" + to_str(os.pid()) + ".txt";
    let hfr = fs.create(hpath);
    guard let hfd_w = hfr else let e = err_of(hfr) { die("fs.create: " + e); }
    let _hw = fs.write(hfd_w as int, b"127.0.0.1 hosts-only.example.test\n");
    let _hc = fs.close(hfd_w as int);
    let _e3 = os.setenv("SLANG_HOSTS", hpath);
    let q_before_hosts = dns_queries(f);
    let dh = net.dial_until("hosts-only.example.test", echo_port, soon());
    guard let hfd = dh else let e = err_of(dh) { die("hosts dial: " + e); }
    net.close(hfd);
    let _rm = os.remove(hpath);
    let _uh = os.unsetenv("SLANG_HOSTS");
    if dns_queries(f) != q_before_hosts { die("hosts hit queried dns server"); }

    let _e4 = os.setenv("SLANG_NET_DNS", "os");
    let dos = net.dial_until("localhost", echo_port, soon());
    guard let osfd = dos else let e = err_of(dos) { die("os fallback dial: " + e); }
    net.close(osfd);
    let _uo = os.unsetenv("SLANG_NET_DNS");
    let _ud = os.unsetenv("SLANG_DNS_SERVER");
    let _ur = os.unsetenv("SLANG_RESOLV_CONF");
    let _rm_r = os.remove(rpath);
    println("6 tls link udp hosts and os fallback ok");

    stop_fake_dns(f);
    net.close(echo_lfd);
}

run();
