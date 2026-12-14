// Low-level networking completeness + network chaos/soak test:
// 1. TCP half-close (shutdown_write) + getsockname/getpeername (local_addr/peer_addr)
// 2. Batch UDP I/O (send_batch_until / recv_batch_until: sendmmsg/recvmmsg on Linux)
// 3. Unix SOCK_DGRAM (unix_dgram_bind / unix_dgram_dial)
// 4. Unix socketpair + SCM_RIGHTS FD passing (unix_pair / send_fd_until / recv_fd_until)
// 5. Chaos storm: slowloris peers, abrupt RST (linger=0), half-closed peers,
//    DNS deadline timeout, and FD-leak + task-drain assertions.

import "net";
import "os";
import "strings";
import "time";

fn fail(msg: str) {
    println("FAIL " + msg);
    exit(1);
}

fn require(ok: bool, msg: str) {
    if !ok { fail(msg); }
}

fn read_until_eof(fd: i32, dl: until) -> bytes {
    let out = b"";
    while true {
        guard let chunk = net.recv_until(fd, 4096, dl) else |e| {
            fail("read_until_eof: " + e);
        }
        if len(chunk) == 0 {
            break;
        }
        out = out + chunk;
    }
    return out;
}

// ---- 1. Half-close + local_addr / peer_addr ----
fn half_close_server(lfd: i32, done: chan[bool]) {
    let dl = until_of(time.mono() + 5000000000);
    guard let cfd = net.accept(lfd) else |e| { fail("accept half-close: " + e); }
    guard let la = net.local_addr(cfd) else |e| { fail("server local_addr: " + e); }
    guard let pa = net.peer_addr(cfd) else |e| { fail("server peer_addr: " + e); }
    require(strings.contains(la, ":"), "server local_addr has port");
    require(strings.contains(pa, ":"), "server peer_addr has port");
    let got = read_until_eof(cfd, dl);
    require(got == b"half-open-req", "server read before client FIN");
    // Client half-closed its write side, so server can still write back!
    guard let _w = net.send_until(cfd, b"half-open-resp", dl) else |e| {
        fail("server write after client SHUT_WR: " + e);
    }
    net.close(cfd);
    chan_send(done, true);
}

fn test_half_close_and_addrs() {
    let dl = until_of(time.mono() + 5000000000);
    guard let lfd = net.listen(0) else |e| { fail("listen: " + e); }
    guard let port = net.port(lfd) else |e| { fail("port: " + e); }
    guard let laddr = net.local_addr(lfd) else |e| { fail("listener local_addr: " + e); }
    require(strings.contains(laddr, ":" + to_str(port)), "listener local_addr matches port");

    let done: chan[bool] = make_chan(1);
    spawn half_close_server(lfd, done);

    guard let cfd = net.dial_until("127.0.0.1", port, dl) else |e| { fail("dial: " + e); }
    guard let ca = net.local_addr(cfd) else |e| { fail("client local_addr: " + e); }
    guard let cp = net.peer_addr(cfd) else |e| { fail("client peer_addr: " + e); }
    require(strings.contains(ca, "127.0.0.1:"), "client local_addr ipv4");
    require(cp == "127.0.0.1:" + to_str(port), "client peer_addr matches server");

    guard let _w = net.send_until(cfd, b"half-open-req", dl) else |e| { fail("client send: " + e); }
    guard let _sh = net.shutdown_write(cfd) else |e| { fail("shutdown_write: " + e); }
    let resp = read_until_eof(cfd, dl);
    require(resp == b"half-open-resp", "client read response after shutdown_write");

    net.close(cfd);
    let _d = chan_recv(done);
    net.close(lfd);
}

// ---- 2. Batch UDP (send_batch_until / recv_batch_until) ----
fn test_udp_batch() {
    let dl = until_of(time.mono() + 5000000000);
    guard let srv = net.udp_bind("127.0.0.1", 0) else |e| { fail("udp_bind srv: " + e); }
    guard let port = net.port(srv) else |e| { fail("udp port: " + e); }
    guard let cli = net.udp_bind("127.0.0.1", 0) else |e| { fail("udp_bind cli: " + e); }
    guard let to = net.udp_addr("127.0.0.1", port, dl) else |e| { fail("udp_addr: " + e); }

    let batch: [bytes] = [
        b"pkt-0", b"pkt-1", b"pkt-2", b"pkt-3",
        b"pkt-4", b"pkt-5", b"pkt-6", b"pkt-7",
    ];
    guard let sent = net.send_batch_until(cli, batch, to, dl) else |e| {
        fail("send_batch_until: " + e);
    }
    require(sent == 8, "send_batch_until sent all 8");

    let received = 0;
    while received < 8 {
        guard let res = net.recv_batch_until(srv, 16, 256, dl) else |e| {
            fail("recv_batch_until: " + e);
        }
        require(len(res) >= 2 && (len(res) % 2) == 0, "recv_batch pairs");
        let n = len(res) / 2;
        for i in 0..n {
            let data = res[i * 2];
            let sender = net.addr_str(res[i * 2 + 1]);
            require(strings.has_prefix(to_str(data), "pkt-"), "batch payload prefix");
            require(strings.has_prefix(sender, "127.0.0.1:"), "batch sender addr");
        }
        received = received + n;
    }
    require(received == 8, "received all 8 batch datagrams");
    net.close(cli);
    net.close(srv);
}

// ---- 3. Unix SOCK_DGRAM ----
fn test_unix_dgram() {
    let dl = until_of(time.mono() + 5000000000);
    let path = "/tmp/slang_udgram_" + to_str(time.mono()) + ".sock";
    guard let srv = net.unix_dgram_bind(path) else |e| { fail("unix_dgram_bind: " + e); }
    guard let la = net.local_addr(srv) else |e| { fail("unix local_addr: " + e); }
    require(strings.has_prefix(la, "unix:"), "unix local_addr prefix");

    guard let cli = net.unix_dgram_dial(path) else |e| { fail("unix_dgram_dial: " + e); }
    guard let _w = net.send_until(cli, b"unix-dgram-hello", dl) else |e| {
        fail("unix dgram send: " + e);
    }
    guard let got = net.recv_until(srv, 256, dl) else |e| {
        fail("unix dgram recv: " + e);
    }
    require(got == b"unix-dgram-hello", "unix dgram payload");

    net.close(cli);
    net.close(srv);
    let _rm = os.remove(path);
}

// ---- 4. Unix socketpair + SCM_RIGHTS FD passing ----
fn test_scm_rights_fd_passing() {
    let dl = until_of(time.mono() + 5000000000);
    guard let ctrl = net.unix_pair() else |e| { fail("unix_pair ctrl: " + e); }
    guard let data = net.unix_pair() else |e| { fail("unix_pair data: " + e); }

    // Pass data[1] over ctrl[0] -> ctrl[1] via SCM_RIGHTS.
    guard let _sf = net.send_fd_until(ctrl[0], b"fd", data[1], dl) else |e| {
        fail("send_fd_until: " + e);
    }
    guard let transferred = net.recv_fd_until(ctrl[1], dl) else |e| {
        fail("recv_fd_until: " + e);
    }
    require(transferred >= 0 && transferred != data[1], "received distinct dup fd");

    // Close original data[1]; transferred fd must still communicate with data[0]!
    net.close(data[1]);
    guard let _w = net.send_until(data[0], b"via-scm-rights", dl) else |e| {
        fail("send on data[0]: " + e);
    }
    guard let got = net.recv_until(transferred, 256, dl) else |e| {
        fail("recv on transferred fd: " + e);
    }
    require(got == b"via-scm-rights", "SCM_RIGHTS transferred fd payload");

    net.close(transferred);
    net.close(data[0]);
    net.close(ctrl[0]);
    net.close(ctrl[1]);
}

// ---- 5. Network chaos storm (slowloris, abrupt RST, half-close, DNS timeout, FD leak check) ----
fn chaos_conn_handler(cfd: i32, done: chan[bool]) {
    // Enforce a strict 40ms read deadline so slowloris peers never wedge tasks.
    let dl = until_of(time.mono() + 40000000);
    let r = net.recv_until(cfd, 1024, dl);
    if let data = r {
        if len(data) > 0 {
            let _w = net.send_until(cfd, b"ok:" + data, until_of(time.mono() + 40000000));
        }
    }
    net.close(cfd);
    chan_send(done, true);
}

fn chaos_accept_loop(lfd: i32, total: int, done: chan[bool]) {
    let child_done: chan[bool] = make_chan(64);
    let accepted = 0;
    for _i in 0..total {
        guard let cfd = net.accept(lfd) else |_e| { break; }
        accepted = accepted + 1;
        spawn chaos_conn_handler(cfd, child_done);
    }
    for _i in 0..accepted {
        let _c = chan_recv(child_done);
    }
    chan_send(done, true);
}

fn slowloris_peer(port: int, done: chan[bool]) {
    let dl = until_of(time.mono() + 2000000000);
    if let cfd = net.dial_until("127.0.0.1", port, dl) {
        // Stall without sending anything until server times us out and closes.
        let _r = net.recv_until(cfd, 64, until_of(time.mono() + 200000000));
        net.close(cfd);
    }
    chan_send(done, true);
}

fn rst_peer(port: int, done: chan[bool]) {
    let dl = until_of(time.mono() + 2000000000);
    if let cfd = net.dial_until("127.0.0.1", port, dl) {
        // SO_LINGER {1, 0} forces an immediate TCP RST on close.
        let _opt = net.set_opt(cfd, "linger", 0);
        let _w = net.send_until(cfd, b"x", dl);
        net.close(cfd);
    }
    chan_send(done, true);
}

fn halfclose_peer(port: int, done: chan[bool]) {
    let dl = until_of(time.mono() + 2000000000);
    if let cfd = net.dial_until("127.0.0.1", port, dl) {
        let _w = net.send_until(cfd, b"hi", dl);
        let _sh = net.shutdown_write(cfd);
        let _r = net.recv_until(cfd, 64, dl);
        net.close(cfd);
    }
    chan_send(done, true);
}

fn probe_lowest_fd() -> i32 {
    guard let p = net.unix_pair() else |e| { fail("probe unix_pair: " + e); }
    let low = p[0];
    net.close(p[0]);
    net.close(p[1]);
    return low;
}

fn test_chaos_storm() {
    let fd_before = probe_lowest_fd();

    guard let lfd = net.listen(0) else |e| { fail("chaos listen: " + e); }
    guard let port = net.port(lfd) else |e| { fail("chaos port: " + e); }

    let total = 24; // 8 slowloris + 8 abrupt RST + 8 half-close
    let srv_done: chan[bool] = make_chan(1);
    spawn chaos_accept_loop(lfd, total, srv_done);

    let peer_done: chan[bool] = make_chan(32);
    for _i in 0..8 {
        spawn slowloris_peer(port, peer_done);
        spawn rst_peer(port, peer_done);
        spawn halfclose_peer(port, peer_done);
    }
    for _i in 0..total {
        let _p = chan_recv(peer_done);
    }
    let _s = chan_recv(srv_done);
    net.close(lfd);

    // Expired deadline dial must fail immediately with "timeout".
    let expired = until_of(time.mono() - 1000000);
    let tr = net.dial_until("127.0.0.1", port, expired);
    if let fd = tr {
        net.close(fd);
        fail("expired dial_until should fail");
    } else {
        require(err_of(tr) == "timeout", "expired dial_until returns timeout");
    }

    let fd_after = probe_lowest_fd();
    require(fd_after == fd_before,
            "FD leak detected: before=" + to_str(fd_before) + " after=" + to_str(fd_after));
}

test_half_close_and_addrs();
test_udp_batch();
test_unix_dgram();
test_scm_rights_fd_passing();
test_chaos_storm();
println("PASS net_chaos");
