# net

> Package net.

TCP listener/dialer built on `bytes` and fixed-width ints; every
fallible call returns a `result[_, str]` unwrapped with `guard let`.

```slang
import "net";

let lr: result[i32, str] = net.listen(8080);   // 0 = ephemeral port
guard let lfd = lr else { exit(1); }

let pr: result[i32, str] = net.port(lfd);      // assigned port number

let ar: result[i32, str] = net.accept(lfd);    // blocks until a peer connects
guard let cfd = ar else { exit(1); }

net.send(cfd, b"hello");
let rr: result[bytes, str] = net.recv(cfd, 4096);
let data: bytes = rr ?? b"";

net.nonblock(cfd);                              // switch to non-blocking mode
let wr: result[bytes, str] = net.recv(cfd, 16); // "would block" err if idle
net.close(cfd);
```


`net.idle_alive(fd) -> bool` and `net.tls_idle_alive(ssl) -> bool`
report whether an IDLE connection is still reusable: true only when the
peer has neither closed nor sent anything. One non-blocking `MSG_PEEK`,
nothing consumed; the TLS form is also false when OpenSSL holds
decrypted-but-unread bytes. They exist for connection pools, and they
are a primitive rather than a `recv_until` with an expired deadline
because `recv_until` checks its deadline *before* touching the socket —
it would report every dead connection as alive.

##### Deadlines

`net.recv` and `net.send` wait for as long as the peer takes, which on
a public listener is indefinitely: a client that connects and then
neither sends nor reads parks the serving task on the reactor forever,
holding its stack and its GC roots. That is slowloris, and the defence
is `recv_until` / `send_until`, which take an `until` — an absolute
monotonic instant, not a duration:

```slang
import "net";
import "time";

let deadline = until_of(time.mono() + 5000000000);   // 5s from now
guard let data = net.recv_until(cfd, 4096, deadline) else |e| {
    if e == "timeout" { net.close(cfd); return; }    // peer went quiet
    log.error("recv: " + e);                         // peer broke
    return;
}
```

`"timeout"` is a reserved error string: it means the deadline passed.
`"closed"` is the other: another task called `net.close` on this fd
while this call was parked on it. Those are the only error texts these
calls invent rather than take from the OS. Every other error is
`strerror`/OpenSSL text as before.

One asymmetry worth knowing: a `send_until` that times out **has
already written some bytes**, and `result[i32, str]` has no room to
report both "timed out" and "wrote this much". A `"timeout"` from
`send_until` therefore means the stream is at an unknown offset and the
connection must be closed, not retried. For a framed protocol that is
the right contract regardless — a half-written frame is unrecoverable.

An `until` is opaque: it cannot be compared or turned back into a
number, so code that holds two deadlines combines them with
`until_min(a, b)`, the earlier of the two (`until_never()` is later than
any instant). That is how a call gives up at its own timeout or the
caller's deadline, whichever comes first:

```slang
let attempt = until_min(deadline, until_of(time.mono() + 1000000000));
let rr = net.recv_until(cfd, 4096, attempt);   // 1s, or less if deadline is sooner
```

`until_hit(u)` says whether `u` has passed (never for `until_never()`).

`net.tls_recv_until` / `net.tls_send_until` are the same thing over
TLS, with the same reserved string. The `link` API takes an `until` on
`accept`/`send`/`recv` already.

`net.dial_until(host, port, deadline)` bounds connecting: the DNS lookup
and the TCP connect together. Standard dials resolve `AAAA` and `A`
concurrently over non-blocking UDP/TCP sockets parked on the reactor
(with `/etc/resolv.conf`, `/etc/hosts`, `localhost` loopback per RFC 6761,
search domains/`ndots`, CNAME following, and a shared TTL + RFC 2308
negative cache), so a deadline passing cancels the lookup cleanly instead
of abandoning work on a resolver thread. `/etc/hosts` misses and OS-scoped
cases (`.local` mDNS, custom `nsswitch.conf` backends, macOS
`/etc/resolver/*`, missing resolv.conf nameservers, or `SLANG_NET_DNS=os`)
fall back to the lazy OS resolver thread. `SLANG_DNS_STAT=1` prints
lookup/cache/Happy Eyeballs counts on exit.

`net.dial`, `net.dial_until`, `net.tls_dial`, `net.tls_dial_until` and
`link_dial` race IPv6 and IPv4 using Happy Eyeballs (RFC 8305): when
`A` resolves before `AAAA`, connects wait at most 50 ms for `AAAA`, then
addresses are tried alternating families with a 250 ms stagger between
attempts. The first to connect wins and the rest are closed, so a slow
AAAA or broken IPv6 route never stalls a dial for a full timeout. An IP
literal, IPv4 or IPv6, skips DNS completely.

##### DNS SRV and TXT lookups

Atlas connection strings use DNS SRV and TXT records. `net.lookup_srv_until`
and `net.lookup_txt_until` expose those records without blocking a slang
worker; each lookup takes an absolute `until` deadline:

```slang
import "net";
import "time";
let deadline = until_of(time.mono() + 5000000000);
guard let records = net.lookup_srv_until("_mongodb._tcp.cluster.example", deadline) else |e| { println(e); exit(1); }
// Each SRV item is "priority:weight:port:target".

guard let options = net.lookup_txt_until("cluster.example", deadline) else |e| { println(e); exit(1); }
// Each TXT item is one record with its DNS character-strings concatenated.
```

An empty TXT list means the domain has no TXT defaults. SRV targets retain
priority and weight so a client can apply its own ordering policy. The
resolver checks the response question and each returned record owner, rejects
malformed names and oversized or truncated answers, and returns `"timeout"`
when the deadline expires. At most 64 SRV/TXT lookups may be outstanding per
process, bounding their answer buffers to about 4 MiB; excess calls return
`"DNS resolver request limit reached"`. The C resolver library is
linked only by programs that call either record lookup; ordinary `net`
programs keep their existing link dependencies.

##### Unix-domain sockets

`net.dial_unix(path, deadline)` connects to a Unix-domain stream socket
and `net.listen_unix(path)` listens on one (accept with `net.accept`).
The fds work with every fd-based call — `send`/`recv` and their `_until`
forms, `close`, `idle_alive`. `listen_unix` refuses a path that already
exists rather than deleting it, since the file may belong to a server
that is still running; remove a stale one with `os.remove` first. A path
longer than the platform allows (104 bytes on macOS, 108 on Linux) is an
error, not truncated.

##### Sending files

`net.send_file(sock, file, offset, count)` sends `count` bytes of a file
(an fd from `fs.open`) starting at `offset`, or the rest of the file for
a negative `count`. On Linux and macOS it is `sendfile(2)`: the kernel
moves the bytes from the page cache to the socket, never copying them
through the program or onto the slang heap. It returns the count sent,
short only if the file ended first.

```slang
let fr = fs.open("public/app.js");
guard let file = fr else { return; }
let sr = net.send_file_until(cfd, file, 0, -1, deadline);  // the whole file
fs.close(file);
```

`net.tls_send_file` / `tls_send_file_until` do the same over TLS, which
has to encrypt in user space: the bytes go through one pooled 64 KB
buffer, still never the slang heap. A `"timeout"` leaves the stream at
an unknown offset, as with `send_until`, so close the connection. A page
that is not in the page cache is read from disk on the calling worker,
as `fs.pread` does.
##### Listener and socket options

`net.listen_with(host, port, opts)` is `net.listen` with a bind address
and options. `host` is an IP literal, IPv4 or IPv6, or `""` for any
IPv4 address. `opts` is a list of words separated by spaces or commas;
an unknown word is an error, not ignored:

| Option | Effect |
|---|---|
| `reuseport` | `SO_REUSEPORT`: several listeners on one port, the kernel spreading connections between them (one per core) |
| `v6only` | an IPv6 listener that refuses IPv4-mapped connections; without it, `"::"` takes both on every system |
| `backlog=N` | the accept queue length (default 1024; the kernel may cap it) |
| `fastopen=N` | TCP Fast Open with a queue of N, where the kernel allows it |

```slang
let lr = net.listen_with("0.0.0.0", 8080, "reuseport backlog=4096");
```

`net.set_opt(fd, name, value)` and `net.get_opt(fd, name)` set and read
options on any socket by name. Booleans are 0 or 1, and times are in
seconds:

| Name | Option |
|---|---|
| `nodelay` | `TCP_NODELAY`: send small writes now, without Nagle's delay |
| `keepalive`, `keepidle`, `keepintvl`, `keepcnt` | TCP keepalive on/off, idle time before probes, interval between them, probes before giving up |
| `quickack` | `TCP_QUICKACK` (Linux only; elsewhere the error `"option not supported on this system"`) |
| `rcvbuf`, `sndbuf` | kernel buffer sizes (Linux reads back double what was set) |
| `linger` | seconds `close` waits to flush unsent data; `-1` off (the default), `0` resets the connection |
| `broadcast` | `SO_BROADCAST`, for UDP |
| `ttl`, `multicast_ttl`, `multicast_loop` | IPv4 or IPv6 by the socket's family |
##### UDP

Datagram sockets use the same fds, reactor and deadlines as TCP. A peer
address is an opaque `bytes` value: `recv_from` hands back the sender's
and `send_to` takes it as is, so a reply never resolves a name or
formats a string. `net.udp_addr` resolves one ahead of time; print one
with `net.addr_str`.

```slang
import "net";
import "time";

guard let fd = net.udp_bind("0.0.0.0", 5353) else |e| { println(e); exit(1); }   // "" also means any IPv4 address
while true {
    let rr = net.recv_from(fd, 0);            // 0 = up to 65535 bytes
    guard let dgram = rr else { break; }
    // dgram[0] is the data, dgram[1] the sender
    net.send_to(fd, dgram[0], dgram[1]);       // echo it back
    println(net.addr_str(dgram[1]));           // "203.0.113.7:41000"
}
```

- `udp_bind(host, port)`: `host` is an IP literal (IPv4 or IPv6) or `""`.
  `udp_bind_shared` also sets `SO_REUSEADDR` and `SO_REUSEPORT`, for
  several sockets on one port: multicast listeners, or one socket per
  core.
- `udp_dial(host, port, deadline)`: a connected socket. `net.send` and
  `net.recv` work on it, and the kernel drops datagrams from anyone else.
  Use `send` on it, not `send_to`: macOS refuses an address on a connected
  socket.
- `send_to` / `send_to_until` send one whole datagram; `recv_from` /
  `recv_from_until` receive one as `[data, sender]`. A datagram longer
  than `max` is the error `"truncated"` rather than a silent cut.
- `udp_join(fd, group, iface)` / `udp_leave` manage multicast membership,
  IPv4 or IPv6 by the group's form; `iface` `""` lets the kernel choose.

An address's bytes are this process's sockaddr, not a wire format: don't
store them or send them to another machine.

See `examples/httpd/` for a minimal HTTP server on `link` plus the
`http` stdlib package.

`net.tls_*` adds a TLS listener/dialer on top of the plain `net`
primitives above, built on OpenSSL (linked automatically, and only
when a program actually calls one of these — a plain-TCP `net`
program stays dependency-free). A `SSL_CTX`-equivalent config is
created once (`tls_server_ctx` / `tls_client_ctx`) and reused across
many connections; each connection is a separate `rawptr` handle. A
context you no longer need is freed with `net.tls_ctx_free(ctx)`: each
connection keeps its own reference, so freeing the context while
connections made from it are still open is safe. A context made for a
single connection can be freed right after `tls_dial` / `tls_upgrade`.

```slang
import "net";

// server: load a cert + key once, reuse the context for every connection
let sctx_r: result[rawptr, str] = net.tls_server_ctx("cert.pem", "key.pem");
guard let sctx = sctx_r else { exit(1); }

let lr: result[i32, str] = net.listen(8443);
guard let lfd = lr else { exit(1); }
let ar: result[rawptr, str] = net.tls_accept(lfd, sctx);  // TCP accept + handshake
guard let sconn = ar else { exit(1); }
net.tls_send(sconn, b"hello");
net.tls_close(sconn);

// client: verify against a CA file, or "" for the system trust store
let cctx_r: result[rawptr, str] = net.tls_client_ctx("");
guard let cctx = cctx_r else { exit(1); }
let dr: result[rawptr, str] = net.tls_dial("example.com", 443, cctx);
guard let cconn = dr else { exit(1); }
let rr: result[bytes, str] = net.tls_recv(cconn, 4096);
net.tls_close(cconn);
```

Client verification is strict by default: `tls_client_ctx` enables
peer verification, and `tls_dial` checks the certificate against
*both* the CA and the hostname you asked for (`SSL_set1_host` — the
check that's easy to forget and, if skipped, leaves you with "TLS"
that validates a certificate chain without checking it belongs to
the host you're actually talking to). Sending/receiving is blocking,
same as plain `net` — call these from a `spawn`ed task if you need a
connection handled without stalling anything else.

**ALPN** (RFC 7301) negotiates the protocol during the handshake, which
is how HTTP/2 over TLS is selected — there is no in-band upgrade.
`tls_ctx_alpn(ctx, "h2,http/1.1")` sets the list on a server context (in
preference order, so the *server* decides) or the offer on a client one,
and `tls_alpn(conn)` returns what was actually negotiated, or `""` if
the peer offered nothing that overlapped. The list is comma-separated,
not the length-prefixed wire form; building that by hand is an easy way
to produce a subtly broken handshake. A client offering no protocol we
support completes the handshake without ALPN rather than failing, so it
simply falls back to HTTP/1.1.

```slang
net.tls_ctx_alpn(sctx, "h2,http/1.1");
let conn = ...;                  // after tls_accept or tls_accept_fd
if net.tls_alpn(conn) == "h2" { serve_h2(conn); } else { serve_h1(conn); }
```

`net.tls_accept_fd(cfd, sctx, deadline)` runs the server handshake on an
fd returned by `net.accept` so handshakes run concurrently in spawned
tasks rather than serializing the accept loop; on failure `cfd` stays
open for the caller to close. `net.tls_peer(ssl)` returns the peer IPv4/IPv6
address string (or `""`).

Mutual TLS: `tls_ctx_require_client(sctx, client_ca)` on the server
context demands a client certificate chained to that CA
(`SSL_VERIFY_FAIL_IF_NO_PEER_CERT`). The client presents one with
`tls_ctx_use_cert(cctx, cert, key)`. Extra server names on one
listener: `tls_ctx_add_sni(sctx, host, cert, key)` swaps in that
cert when the ClientHello SNI matches; unmatched names keep the
default `tls_server_ctx` cert. `require_client` applies to SNI
certs too, regardless of call order. TLS 1.3 can let `tls_dial`
return before the server has rejected a missing client certificate;
the first send or recv then fails. `tls_peer_certs(conn)` returns the
peer's chain, leaf first, as concatenated DER (empty when it sent none):
on a server under `require_client`, the verified client identity. Read
it with `x509.parse_der`.

**STARTTLS**: `tls_upgrade(fd, host, ctx)` runs a client handshake on a
socket from `net.dial` that has already spoken cleartext — how Postgres,
SMTP and IMAP switch to TLS. Verification is exactly `tls_dial`'s,
hostname included, which is why the host is an argument: an fd does not
remember what was dialled. On failure the fd is left open for the caller
to close; on success it belongs to the returned handle and `tls_close`
closes it. Read no further than the server's go-ahead before upgrading:
anything a man in the middle queued behind it would otherwise be trusted
as if it had arrived encrypted (libpq's CVE-2021-23222).
`tls_upgrade_until(fd, host, ctx, deadline)` bounds the handshake; a
server that stops answering part way through gives `"timeout"`.
`tls_dial_until(host, port, ctx, deadline)` is `tls_dial` with one
deadline over the lookup, the connect and the handshake: an unreachable
host gives `"timeout"` at the deadline instead of after the OS connect
timeout, which is over a minute on macOS. Like `dial`, both try every
address the name resolves to.

**TLS on a `link`**: `c.tls_accept(ctx, deadline)` runs the server
handshake on a link you already accepted, and from then on the link's
`send`/`recv` go through the session. Everything written against a link
-- `http.read_frame`, `http.write`, a whole server loop -- serves HTTPS
without a second code path, and a plain link pays one pointer test per
call. Run it in the connection's own task, not the accept loop, so one
slow handshake holds up nobody else:

```slang
fn serve(c: link, ctx: rawptr) {
    guard let _h = c.tls_accept(ctx, until_of(time.mono() + 10000000000)) else |e| {
        return;                  // a scanner, a plaintext client, a timeout
    }
    // read_frame / write on c exactly as over plain TCP
}
```

It returns `result[int, fault]`: `timeout` when the deadline passes,
`closed` when the client hangs up during the handshake (browsers'
preconnects do), and `io` with OpenSSL's reason otherwise (`tls http
request` is a plaintext client). Client certificates are checked as
`tls_accept` checks them, and `c.peer_certs()` returns the client's chain
as concatenated DER for `x509.parse_der` (empty bytes before TLS, or when
the client sent none). The session is freed, with a close_notify, when
the link is; a second `tls_accept` on the same link is an error.

**Reading and writing from two tasks**: a `link` is move-only, so one task
owns it -- and a task parked in `recv` cannot also send. `c.split()` returns
a second link on the same connection for a writer task, which is what a
server pushing to a client needs (a WebSocket broadcast, server-sent
events):

```slang
fn writer(w: link, out: chan[bytes]) {
    let mut_w = w;
    while true {
        let m = chan_recv(out);
        guard let b = m else { return; }          // closed: done
        let sr = mut_w.send_bytes(b, until_of(time.mono() + 10000000000));
        guard let _n = sr else { return; }        // the peer is gone
    }
}

let sr = c.split();
guard let w = sr else { return; }
let out: chan[bytes] = make_chan(256);
spawn writer(w, out);
// this task keeps reading c; anyone holding `out` can write to the client
```

From then on `c` only reads and the returned link only writes: a send on
the reader or a recv on the writer is an `io` fault saying which to use,
since two senders could interleave partial writes. Ending the reader (its
binding goes out of scope) shuts the connection down for both halves, so
a writer blocked on a client that stopped reading fails at once; ending
the writer leaves the reader working. Each half holds its own fd, so a
half never writes to a number the kernel has reused. Over TLS, start TLS
first (`tls_accept` on a split link is refused): both halves then share
the session, one OpenSSL call at a time. A link splits once.

## API

### `net.listen(int) -> result[i32,str]`

### `net.port(int) -> result[i32,str]`

### `net.accept(int) -> result[i32,str]`

### `net.dial(str, int) -> result[i32,str]`

### `net.dial_until(str, int, until) -> result[i32,str]`

### `net.lookup_srv_until(str, until) -> result[[str],str]`

### `net.lookup_txt_until(str, until) -> result[[str],str]`

### `net.dial_unix(str, until) -> result[i32,str]`

### `net.listen_unix(str) -> result[i32,str]`

### `net.send(int, bytes) -> result[i32,str]`

### `net.recv(int, int) -> result[bytes,str]`

### `net.recv_until(int, int, until) -> result[bytes,str]`

### `net.send_until(int, bytes, until) -> result[i32,str]`

### `net.close(int)`

### `net.idle_alive(int) -> bool`

### `net.nonblock(int) -> result[bool,str]`

### `net.inherited() -> [i32]`

### `net.send_file(int, int, int, int) -> result[int,str]`

### `net.send_file_until(int, int, int, int, until) -> result[int,str]`

### `net.listen_with(str, int, str) -> result[i32,str]`

### `net.set_opt(int, str, int) -> result[bool,str]`

### `net.get_opt(int, str) -> result[int,str]`

### `net.udp_bind(str, int) -> result[i32,str]`

### `net.udp_bind_shared(str, int) -> result[i32,str]`

### `net.udp_dial(str, int, until) -> result[i32,str]`

### `net.udp_addr(str, int, until) -> result[bytes,str]`

### `net.addr_str(bytes) -> str`

### `net.send_to(int, bytes, bytes) -> result[i32,str]`

### `net.send_to_until(int, bytes, bytes, until) -> result[i32,str]`

### `net.recv_from(int, int) -> result[[bytes],str]`

### `net.recv_from_until(int, int, until) -> result[[bytes],str]`

### `net.udp_join(int, str, str) -> result[bool,str]`

### `net.udp_leave(int, str, str) -> result[bool,str]`

### `net.shutdown(int, str) -> result[bool,str]`

### `net.shutdown_read(int) -> result[bool,str]`

### `net.shutdown_write(int) -> result[bool,str]`

### `net.local_addr(int) -> result[str,str]`

### `net.peer_addr(int) -> result[str,str]`

### `net.send_batch_until(int, [bytes], bytes, until) -> result[i32,str]`

### `net.recv_batch_until(int, int, int, until) -> result[[bytes],str]`

### `net.unix_dgram_bind(str) -> result[i32,str]`

### `net.unix_dgram_dial(str) -> result[i32,str]`

### `net.unix_pair() -> result[[i32],str]`

### `net.send_fd_until(int, bytes, int, until) -> result[i32,str]`

### `net.recv_fd_until(int, until) -> result[i32,str]`

### `net.tls_server_ctx(str, str) -> result[rawptr,str]`

### `net.tls_client_ctx(str) -> result[rawptr,str]`

### `net.tls_accept(int, rawptr) -> result[rawptr,str]`

### `net.tls_accept_fd(int, rawptr, until) -> result[rawptr,str]`

### `net.tls_peer(rawptr) -> str`

### `net.tls_dial(str, int, rawptr) -> result[rawptr,str]`

### `net.tls_dial_until(str, int, rawptr, until) -> result[rawptr,str]`

### `net.tls_upgrade(int, str, rawptr) -> result[rawptr,str]`

### `net.tls_upgrade_until(int, str, rawptr, until) -> result[rawptr,str]`

### `net.tls_send(rawptr, bytes) -> result[i32,str]`

### `net.tls_recv(rawptr, int) -> result[bytes,str]`

### `net.tls_recv_until(rawptr, int, until) -> result[bytes,str]`

### `net.tls_send_until(rawptr, bytes, until) -> result[i32,str]`

### `net.tls_close(rawptr)`

### `net.tls_ctx_free(rawptr)`

### `net.tls_send_file(rawptr, int, int, int) -> result[int,str]`

### `net.tls_send_file_until(rawptr, int, int, int, until) -> result[int,str]`

### `net.tls_idle_alive(rawptr) -> bool`

### `net.tls_ctx_require_client(rawptr, str) -> result[bool,str]`

### `net.tls_ctx_use_cert(rawptr, str, str) -> result[bool,str]`

### `net.tls_ctx_add_sni(rawptr, str, str, str) -> result[bool,str]`

### `net.tls_ctx_alpn(rawptr, str) -> result[bool,str]`

### `net.tls_alpn(rawptr) -> str`

### `net.tls_peer_certs(rawptr) -> bytes`

### `net.tls_ctx_session_cache(rawptr, int) -> result[bool,str]`

### `net.tls_reused(rawptr) -> bool`

### `net.tls_version(rawptr) -> str`

### `net.tls_cipher(rawptr) -> str`

### `net.tls_ctx_min_version(rawptr, str) -> result[bool,str]`

### `net.tls_ctx_max_version(rawptr, str) -> result[bool,str]`

### `net.tls_ctx_ciphers(rawptr, str, str) -> result[bool,str]`

### `net.tls_ctx_use_cert_pem(rawptr, str, str) -> result[bool,str]`

### `net.tls_ctx_reload_cert(rawptr, str, str) -> result[bool,str]`

### `net.tls_ctx_set_sni_pem(rawptr, str, str, str) -> result[bool,str]`

### `net.tls_ctx_set_ocsp_staple(rawptr, bytes) -> result[bool,str]`

### `net.tls_ctx_request_ocsp(rawptr, int) -> result[bool,str]`

### `net.tls_ocsp_response(rawptr) -> bytes`

### `net.quic_client_ctx(str) -> result[rawptr,str]`

### `net.quic_server_ctx(str, str) -> result[rawptr,str]`

### `net.quic_dial(str, int, rawptr, until) -> result[rawptr,str]`

### `net.quic_listen(str, int, rawptr) -> result[rawptr,str]`

### `net.quic_listener_port(rawptr) -> int`

### `net.quic_accept(rawptr, until) -> result[rawptr,str]`

### `net.quic_listener_close(rawptr)`

### `net.quic_alpn(rawptr) -> str`

### `net.quic_close(rawptr, int, str)`

### `net.quic_open_stream(rawptr, int) -> result[rawptr,str]`

### `net.quic_accept_stream(rawptr, until) -> result[rawptr,str]`

### `net.quic_stream_id(rawptr) -> int`

### `net.quic_stream_is_uni(rawptr) -> bool`

### `net.quic_stream_read(rawptr, int, until) -> result[bytes,str]`

### `net.quic_stream_write(rawptr, bytes, until) -> result[i32,str]`

### `net.quic_stream_conclude(rawptr) -> result[bool,str]`

### `net.quic_stream_reset(rawptr, int)`

### `net.quic_stream_close(rawptr)`

---

slang is built and maintained by **Dolphlabs** (Dolph Tech Limited) — https://dolphlabs.com
