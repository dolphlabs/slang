import "net";
import "time";
import "strings";
import "crypto";
import "encoding";
import "timez";
import "json";
import "decimal";

// PostgreSQL client, speaking the frontend/backend protocol (version
// 3.0) over `net`.
//
// Written in slang rather than wrapping libpq for the same reason httpc
// is: libpq's calls block the thread they run on, and a slang task that
// blocks a worker thread stalls every other task queued on it. Here a
// query waiting on the server parks its task on the reactor like any
// other socket read, so a server can hold many connections open on a
// handful of threads.
//
// Every fallible call returns result[_, str], exactly like `sql`, and a
// server-side error keeps the server's own text and SQLSTATE:
//
//     ERROR: relation "nope" does not exist (SQLSTATE 42P01)
//
// A Conn is handled by functions taking it first (pg.query(c, ...))
// rather than methods, for the reason httpc gives: a method cannot yet
// share a name with a package function.
//
// Statements are prepared once per connection: query() keeps each SQL
// text's named statement in a bounded cache (statement_cache_capacity in
// the url, default 256; 0 turns it off), so Postgres parses and plans it
// once instead of on every call.
//
// A cached statement's later runs request binary results for int2/int4/int8,
// bool and bytea; getters preserve the same values and text representation.
//
// WHAT THIS DOES NOT DO, deliberately: no binary floats or binary COPY,
// no Kerberos/GSSAPI, no SCRAM channel binding (SCRAM-SHA-256-PLUS).

// ---- limits ----------------------------------------------------------
//
// A driver trusts the server with its memory: every length on the wire
// is the server's to choose. These bound what one bad or hostile server
// (or a man in the middle, over cleartext) can make a program allocate.

let MAX_MESSAGE = 268435456;      // one protocol message, 256 MiB
let MAX_RESULT = 268435456;       // all cells of one result, 256 MiB
let MAX_SCRAM_ITERATIONS = 1000000;
let READ_CHUNK = 65536;
let MAX_READ = 4194304;
let POOL_REAP = 2000000;          // 2ms between deadline checks of waiters
let STMT_CACHE = 256;             // prepared statements kept per connection
let MAX_STMT_CACHE = 65536;
// What a waiting pool acquire was granted. Each waiter gets exactly one,
// under the pool lock, followed by exactly one send on its wake channel.
let GOT_NONE = 0;
let GOT_CONN = 1;       // a released connection, in Waiter.c
let GOT_DIAL = 2;       // a free slot, already counted in Pool.open: dial it
let GOT_TIMEOUT = 3;
let GOT_CLOSED = 4;
let MAX_NOTIFICATIONS = 10000;    // queued, unread, per connection
let COPY_CHUNK = 1048576;         // CopyData message size when sending

// ---- types -----------------------------------------------------------

pub gc struct Config {
    host: str,
    port: int,
    user: str,
    password: str,
    database: str,
    // "disable" or "require". "require" VERIFIES the certificate chain
    // and the hostname -- unlike libpq, whose "require" encrypts without
    // checking who is on the other end. See parse_url.
    sslmode: str,
    // A PEM bundle to verify the server against, or "" for the system
    // trust store. Managed Postgres (RDS, Cloud SQL, Supabase) is
    // usually signed by the provider's own CA.
    ca_path: str,
    application_name: str,
    // Named statements each connection keeps prepared; 0 prepares none
    // (for a pooler that cannot carry them across server connections).
    statement_cache: int,
    // The TLS context, created on first use and shared by every
    // connection made from this Config -- loading a trust store per
    // connection costs milliseconds. tls_lock guards it.
    tls_ctx: rawptr,
    tls_lock: mutex,
}

gc struct Transport {
    fd: i32,        // the socket; still set after a TLS upgrade
    ssl: rawptr,    // nullptr for cleartext
}

pub gc struct Conn {
    cfg: Config,
    t: Transport,
    buf: bytes,       // received and not yet consumed, from pos
    pos: int,
    // Bumped whenever buf is replaced, so a result holding on to a
    // buffer (see Rows) can tell a new one from the same one.
    gen: int,
    // The message next_msg last read: its type, and where its body sits
    // in buf. Valid until the next read.
    mtyp: int,
    mstart: int,
    mlen: int,
    lock: mutex,
    // Set when the connection can no longer be trusted to be at a
    // message boundary: an I/O error, a timeout, a protocol violation.
    // A broken connection is never used again; `why` says what broke it.
    broken: bool,
    why: str,
    closed: bool,
    // For CancelRequest.
    pid: int,
    secret: int,
    // The ReadyForQuery status: 73 'I' idle, 84 'T' in a transaction,
    // 69 'E' in a failed transaction.
    status: int,
    // ParameterStatus values: server_version, TimeZone, ...
    params: map[str]str,
    in_pool: bool,
    // What the connection is in the middle of, between calls: 0 nothing,
    // 1 a streamed result, 2 COPY FROM STDIN, 3 COPY TO STDOUT. Anything
    // else is refused until it ends.
    mode: int,
    stream_id: int,       // bumped per stream(), to match its Rows
    // The first server error of the exchange in progress.
    server_err: str,
    result_size: int,
    // Notifications from LISTEN, oldest first, and how many were
    // dropped because MAX_NOTIFICATIONS went unread.
    notes: [Notification],
    notes_dropped: int,
    // Prepared statements by SQL text.
    stmts: map[str]Stmt,
    // Outgoing messages for the exchange being built, w[0..wn]; reused
    // by every query on the connection (see w_reset).
    w: bytes,
    wn: int,
    stmt_next: int,
    stmt_tick: int,
    // Statements to close, sent ahead of the next query's messages:
    // evicted ones, and ones whose first use failed.
    stmt_close: [int],
}

// A NOTIFY delivered to a connection that LISTENs on its channel.
// A statement prepared on one connection: named "s<n>", and when it was
// last used, for evicting the least recent.
gc struct Stmt {
    n: int,
    name: str,
    used: int,
    name_b: bytes,      // name as bytes, written into every Bind
    // Result formats to request after the first run has learned the
    // column types. Empty means the first run still uses text.
    fmts: bytes,
    // The result's columns, from the RowDescription of the run that
    // prepared it: a cached statement's later runs skip Describe and
    // take a copy of these. described: they are known.
    cols: [str],
    types: [int],
    described: bool,
}

pub gc struct Notification {
    pid: int,           // the backend that sent it
    channel: str,
    payload: str,
}

// A query parameter. Build one with arg_text, arg_int, arg_float,
// arg_bool, arg_bytes or arg_null.
pub gc struct Arg {
    is_null: bool,
    binary: bool,
    data: bytes,
}

// A buffered result. Read cells with get_text / get_int / get_float /
// get_bool / get_bytes, by row and column index; col() finds an index by
// name.
pub gc struct Rows {
    columns: [str],
    types: [int],     // type OIDs, one per column
    binary_results: bool, // RowDescription says a column is binary
    count: int,       // number of rows
    // Rows affected, from the command tag: INSERT/UPDATE/DELETE/MERGE
    // report the rows they touched, SELECT the rows it returned.
    affected: int,
    tag: str,         // the command tag itself, e.g. "INSERT 0 3"
    // Cell storage, row-major. Deliberately a handful of heap objects
    // however many cells there are: the collector traces every live
    // object on each cycle, and one `bytes` per cell made a million-row
    // result spend seconds marking. The chunks are the connection's own
    // receive buffers, kept rather than copied from; a cell is a
    // location (chunk * 2^32 + offset) and a length, -1 for NULL.
    chunks: [bytes],
    locs: [int],
    lens: [int],
    chunk_gen: int,       // the Conn.gen of the last chunk
    // For a streamed result: which stream() it came from, and whether
    // the last row has been read.
    stream: int,
    done: bool,
}

// Every row as a struct or map, bound by exact column name. Missing optional
// fields and SQL NULL become none; incompatible cells return a named error.
// Compiler-backed: no intermediate JSON text, and binary scalars stay typed.
pub fn rows_as[T](rows: Rows) -> result[[T], str] {
    return __pg_rows_as(rows);
}

// ---- wire encoding ---------------------------------------------------

fn be32(n: int) -> bytes {
    return to_be(n)[4..];
}

fn be16(n: int) -> bytes {
    return to_be(n)[6..];
}

fn byte1(n: int) -> bytes {
    return to_be(n)[7..];
}

fn cstr(s: str) -> bytes {
    return to_bytes(s) + b"\x00";
}

// A typed message: one type byte, then a length that counts itself.
fn msg(typ: int, body: bytes) -> bytes {
    return byte1(typ) + be32(len(body) + 4) + body;
}

fn rd32(b: bytes, at: int) -> int {
    let v = (b[at] << 24) | (b[at + 1] << 16) | (b[at + 2] << 8) | b[at + 3];
    if v >= 2147483648 {
        v = v - 4294967296;
    }
    return v;
}

fn rd16(b: bytes, at: int) -> int {
    let v = (b[at] << 8) | b[at + 1];
    if v >= 32768 {
        v = v - 65536;
    }
    return v;
}

// Reads fields out of one message body. An overrun sets `bad` instead of
// panicking, so a malformed message from the server becomes an error
// the caller can see rather than a crash of the task.
gc struct Cursor {
    b: bytes,
    i: int,
    bad: bool,
}

fn cur_of(b: bytes) -> Cursor {
    return Cursor { b: b, i: 0, bad: false };
}

fn get8(c: Cursor) -> int {
    if c.i + 1 > len(c.b) {
        c.bad = true;
        return 0;
    }
    c.i = c.i + 1;
    return c.b[c.i - 1];
}

fn get16(c: Cursor) -> int {
    if c.i + 2 > len(c.b) {
        c.bad = true;
        return 0;
    }
    c.i = c.i + 2;
    return rd16(c.b, c.i - 2);
}

fn get32(c: Cursor) -> int {
    if c.i + 4 > len(c.b) {
        c.bad = true;
        return 0;
    }
    c.i = c.i + 4;
    return rd32(c.b, c.i - 4);
}

fn get_n(c: Cursor, n: int) -> bytes {
    if n < 0 || c.i + n > len(c.b) {
        c.bad = true;
        return b"";
    }
    c.i = c.i + n;
    return c.b[c.i - n..c.i];
}

fn get_cstr(c: Cursor) -> str {
    let j = c.i;
    while j < len(c.b) {
        if c.b[j] == 0 {
            let s = to_str(c.b[c.i..j]);
            c.i = j + 1;
            return s;
        }
        j = j + 1;
    }
    c.bad = true;
    return "";
}

// Joins receive chunks pairwise, so assembling a large message costs
// O(n log n) copying rather than the O(n^2) of appending chunk by chunk.
fn concat_parts(parts: [bytes]) -> bytes {
    if len(parts) == 0 {
        return b"";
    }
    let cur = parts;
    while len(cur) > 1 {
        let next: [bytes] = [];
        let k = 0;
        while k + 1 < len(cur) {
            push(next, cur[k] + cur[k + 1]);
            k = k + 2;
        }
        if k < len(cur) {
            push(next, cur[k]);
        }
        cur = next;
    }
    return cur[0];
}

// ---- URL -------------------------------------------------------------

fn is_loopback(host: str) -> bool {
    return host == "localhost" || host == "::1" ||
           strings.has_prefix(host, "127.");
}

// postgres://user:password@host:port/database?sslmode=require
//
// Recognised parameters: sslmode, sslrootcert, application_name, host
// and port. Any other parameter is an error rather than ignored: a misspelt
// "sslmdoe=require" that was silently dropped would connect in the
// clear, and nothing would ever say so.
//
// sslmode:
//   disable      cleartext.
//   require      TLS, certificate and hostname verified.
//   verify-full  the same as require (the libpq spelling of it).
//   prefer, allow, verify-ca are refused. The first two fall back to
//   cleartext when TLS fails, which is exactly what an attacker in the
//   middle would arrange; verify-ca checks the chain but not the host.
//
// With no sslmode the default is "require" -- except for a loopback
// host, where it is "disable", because traffic that never leaves the
// machine gains nothing from TLS and a local development server almost
// never has it configured.
//
// A Unix-domain socket is named by its DIRECTORY, as libpq does: either
// percent-encoded as the host (postgres://app@%2Fvar%2Frun%2Fpostgresql/db)
// or as ?host=/var/run/postgresql. The socket file is
// <dir>/.s.PGSQL.<port>. Postgres does not use TLS over one, so sslmode
// defaults to disable and asking for require is an error.
pub fn parse_url(url: str) -> result[Config, str] {
    let rest = "";
    if strings.has_prefix(url, "postgres://") {
        rest = strings.slice(url, 11, len(url));
    } else if strings.has_prefix(url, "postgresql://") {
        rest = strings.slice(url, 13, len(url));
    } else {
        return err("url must begin with postgres:// or postgresql://");
    }

    let query = "";
    let q = strings.find(rest, "?");
    if q >= 0 {
        query = strings.slice(rest, q + 1, len(rest));
        rest = strings.slice(rest, 0, q);
    }

    let database = "";
    let slash = strings.find(rest, "/");
    let authority = rest;
    if slash >= 0 {
        let dr = encoding.url_decode(strings.slice(rest, slash + 1, len(rest)));
        guard let d = dr else let e = err_of(dr) {
            return err("bad database name in url: " + e);
        }
        database = d;
        authority = strings.slice(rest, 0, slash);
    }

    // The LAST '@': a password may itself contain one, percent-encoded
    // or not.
    let user = "";
    let password = "";
    let at = strings.rfind(authority, "@");
    if at >= 0 {
        let userinfo = strings.slice(authority, 0, at);
        authority = strings.slice(authority, at + 1, len(authority));
        let colon = strings.find(userinfo, ":");
        let raw_user = userinfo;
        if colon >= 0 {
            raw_user = strings.slice(userinfo, 0, colon);
            let pr = encoding.url_decode(strings.slice(userinfo, colon + 1,
                                                       len(userinfo)));
            guard let p = pr else let e = err_of(pr) {
                return err("bad password in url: " + e);
            }
            password = p;
        }
        let ur = encoding.url_decode(raw_user);
        guard let u = ur else let e = err_of(ur) {
            return err("bad user in url: " + e);
        }
        user = u;
    }
    if user == "" {
        return err("url has no user: postgres://user:password@host/database");
    }
    if database == "" {
        database = user;    // the server's own default
    }

    let host = authority;
    let port = 5432;
    if strings.has_prefix(authority, "[") {
        let close = strings.find(authority, "]");
        if close < 0 {
            return err("unterminated IPv6 literal in url");
        }
        host = strings.slice(authority, 1, close);
        let tail = strings.slice(authority, close + 1, len(authority));
        if tail != "" {
            if !strings.has_prefix(tail, ":") {
                return err("junk after IPv6 literal in url");
            }
            let pr = to_int(strings.slice(tail, 1, len(tail)));
            guard let p = pr else let e = err_of(pr) {
                return err("bad port in url: " + e);
            }
            port = p;
        }
    } else {
        let colon = strings.rfind(authority, ":");
        if colon >= 0 {
            let pr = to_int(strings.slice(authority, colon + 1, len(authority)));
            guard let p = pr else let e = err_of(pr) {
                return err("bad port in url: " + e);
            }
            port = p;
            host = strings.slice(authority, 0, colon);
        }
    }
    if strings.contains(host, "%") {
        let hr = encoding.url_decode(host);
        guard let h = hr else let e = err_of(hr) {
            return err("bad host in url: " + e);
        }
        host = h;
    }

    let sslmode = "";
    let ca_path = "";
    let app = "";
    let stmt_cache = STMT_CACHE;
    let qurl = "?" + query;
    for k in encoding.query_keys(qurl) {
        let v = encoding.query_get(qurl, k) ?? "";
        if k == "host" {
            host = v;
        } else if k == "port" {
            let pr = to_int(v);
            guard let p = pr else let e = err_of(pr) {
                return err("bad port in url: " + e);
            }
            port = p;
        } else if k == "sslmode" {
            if v == "disable" {
                sslmode = "disable";
            } else if v == "require" || v == "verify-full" {
                sslmode = "require";
            } else if v == "prefer" || v == "allow" {
                return err("sslmode=" + v + " is not supported: it falls " +
                           "back to cleartext when TLS fails. Use " +
                           "sslmode=require or sslmode=disable");
            } else if v == "verify-ca" {
                return err("sslmode=verify-ca is not supported: it does " +
                           "not check the hostname. Use sslmode=require, " +
                           "which verifies both");
            } else {
                return err("unknown sslmode: " + v);
            }
        } else if k == "sslrootcert" {
            ca_path = v;
        } else if k == "application_name" {
            app = v;
        } else if k == "statement_cache_capacity" {
            let sr = to_int(v);
            guard let n = sr else let e = err_of(sr) {
                return err("bad statement_cache_capacity in url: " + e);
            }
            if n < 0 || n > MAX_STMT_CACHE {
                return err("statement_cache_capacity out of range: " + v +
                           " (0 to " + to_str(MAX_STMT_CACHE) + ")");
            }
            stmt_cache = n;
        } else {
            return err("unsupported url parameter: " + k);
        }
    }

    if host == "" {
        return err("url has no host");
    }
    if strings.contains(host, ",") {
        return err("multiple hosts in one url are not supported");
    }
    if port <= 0 || port > 65535 {
        return err("port out of range in url");
    }
    let unix = strings.has_prefix(host, "/");
    if sslmode == "" {
        sslmode = "require";
        if unix || is_loopback(host) {
            sslmode = "disable";
        }
    }
    if unix && sslmode != "disable" {
        return err("sslmode=require cannot be used with a Unix-domain " +
                   "socket: Postgres does not use TLS over one");
    }

    return ok(Config { host: host, port: port, user: user,
                       password: password, database: database,
                       sslmode: sslmode, ca_path: ca_path,
                       application_name: app, statement_cache: stmt_cache,
                       tls_ctx: nullptr, tls_lock: make_mutex() });
}

// ---- transport -------------------------------------------------------

fn tr_send(t: Transport, b: bytes, u: until) -> result[i32, str] {
    if t.ssl == nullptr {
        return net.send_until(t.fd, b, u);
    }
    return net.tls_send_until(t.ssl, b, u);
}

fn tr_recv(t: Transport, max: int, u: until) -> result[bytes, str] {
    if t.ssl == nullptr {
        return net.recv_until(t.fd, max, u);
    }
    return net.tls_recv_until(t.ssl, max, u);
}

fn tr_close(t: Transport) {
    if t.ssl == nullptr {
        net.close(t.fd);
        return;
    }
    net.tls_close(t.ssl);
}

// The TLS context of a Config, made under its lock so that tasks connecting
// for the first time at once share one. Nothing waits on the network here.
fn tls_ctx_of(cfg: Config) -> result[rawptr, str] {
    mutex_lock(cfg.tls_lock);
    defer mutex_unlock(cfg.tls_lock);
    if cfg.tls_ctx == nullptr {
        let cr = net.tls_client_ctx(cfg.ca_path);
        guard let ctx = cr else let e = err_of(cr) {
            return err(e);
        }
        cfg.tls_ctx = ctx;
    }
    return ok(cfg.tls_ctx);
}

// Dial, and negotiate TLS in-band if the Config asks for it: an 8-byte
// SSLRequest, one byte back ('S' or 'N'), then the handshake on the same
// socket. The deadline covers all of it: lookup, connect, handshake.
fn open_transport(cfg: Config, deadline: until) -> result[Transport, str] {
    if strings.has_prefix(cfg.host, "/") {
        let path = cfg.host + "/.s.PGSQL." + to_str(cfg.port);
        let ur = net.dial_unix(path, deadline);
        guard let ufd = ur else let e = err_of(ur) {
            if e == "timeout" {
                return err(e);
            }
            return err("dial " + path + ": " + e);
        }
        return ok(Transport { fd: ufd, ssl: nullptr });
    }
    let dr = net.dial_until(cfg.host, cfg.port, deadline);
    guard let fd = dr else let e = err_of(dr) {
        if e == "timeout" {
            return err(e);
        }
        return err("dial " + cfg.host + ": " + e);
    }
    if cfg.sslmode == "disable" {
        return ok(Transport { fd: fd, ssl: nullptr });
    }

    let sr = net.send_until(fd, b"\x00\x00\x00\x08\x04\xd2\x16\x2f", deadline);
    guard let sent = sr else let e = err_of(sr) {
        net.close(fd);
        return err(e);
    }
    // Exactly ONE byte. Anything the server (or a man in the middle)
    // sent after it must stay in the socket, to be read -- and rejected
    // -- by the TLS handshake. Reading more would treat cleartext
    // injected before the handshake as if it had arrived encrypted:
    // CVE-2021-23222.
    let rr = net.recv_until(fd, 1, deadline);
    guard let answer = rr else let e = err_of(rr) {
        net.close(fd);
        return err(e);
    }
    if len(answer) == 0 {
        net.close(fd);
        return err("server closed the connection during TLS negotiation");
    }
    if answer[0] == 78 {    // 'N'
        net.close(fd);
        return err("server " + cfg.host + " does not support TLS; add " +
                   "sslmode=disable to the url to connect without it");
    }
    if answer[0] != 83 {    // 'S'
        net.close(fd);
        return err("unexpected reply to SSLRequest; is this a Postgres server?");
    }

    let cr = tls_ctx_of(cfg);
    guard let ctx = cr else let e = err_of(cr) {
        net.close(fd);
        return err("tls context: " + e);
    }
    let ur = net.tls_upgrade_until(fd, cfg.host, ctx, deadline);
    guard let ssl = ur else let e = err_of(ur) {
        net.close(fd);
        if e == "timeout" {
            return err(e);
        }
        let hint = "";
        if strings.contains(e, "certificate verify failed") && cfg.ca_path == "" {
            hint = " (if the server uses its provider's own CA, pass its " +
                   "bundle with sslrootcert=/path/to/ca.pem)";
        }
        return err("tls " + cfg.host + ": " + e + hint);
    }
    return ok(Transport { fd: fd, ssl: ssl });
}

// ---- reading messages ------------------------------------------------

gc struct Msg {
    typ: int,
    body: bytes,
}

// Ensure at least `need` unconsumed bytes are buffered. Returns "" or
// the error. (Not a result: this runs twice per message, and a million-
// row result should not allocate two million results to say "ok".)
fn fill(c: Conn, need: int, deadline: until) -> str {
    let have = len(c.buf) - c.pos;
    if have >= need {
        return "";
    }
    let parts: [bytes] = [];
    if have > 0 {
        push(parts, c.buf[c.pos..]);
    }
    c.buf = b"";
    c.pos = 0;
    c.gen = c.gen + 1;
    // On any failure the bytes already read go back into buf: a timeout
    // while WAITING (for a notification) must leave the stream exactly
    // where it was, half a message included.
    while have < need {
        // A large message is read in large pieces: fewer pieces means
        // fewer rounds of joining them. The runtime copies out only what
        // arrived, so asking for more costs nothing when less is there.
        let want = need - have;
        if want < READ_CHUNK {
            want = READ_CHUNK;
        }
        if want > MAX_READ {
            want = MAX_READ;
        }
        let rr = tr_recv(c.t, want, deadline);
        guard let got = rr else let e = err_of(rr) {
            c.buf = concat_parts(parts);
            return e;
        }
        if len(got) == 0 {
            c.buf = concat_parts(parts);
            return "server closed the connection";
        }
        push(parts, got);
        have = have + len(got);
    }
    c.buf = concat_parts(parts);
    return "";
}

// Reads the next message into c.mtyp / c.mstart / c.mlen without copying
// its body. Returns "" or the error.
fn next_msg(c: Conn, deadline: until) -> str {
    let e = fill(c, 5, deadline);
    if e != "" {
        return e;
    }
    let n = rd32(c.buf, c.pos + 1);
    if n < 4 || n > MAX_MESSAGE {
        return "protocol error: message length " + to_str(n);
    }
    let e2 = fill(c, 1 + n, deadline);
    if e2 != "" {
        return e2;
    }
    c.mtyp = c.buf[c.pos];
    c.mstart = c.pos + 5;
    c.mlen = n - 4;
    c.pos = c.pos + 1 + n;
    return "";
}

fn msg_body(c: Conn) -> bytes {
    return c.buf[c.mstart..c.mstart + c.mlen];
}

fn read_msg(c: Conn, deadline: until) -> result[Msg, str] {
    let e = next_msg(c, deadline);
    if e != "" {
        return err(e);
    }
    return ok(Msg { typ: c.mtyp, body: msg_body(c) });
}

// "ERROR: relation \"nope\" does not exist (SQLSTATE 42P01)"
fn format_error(body: bytes) -> str {
    let cur = cur_of(body);
    let severity = "";
    let localized = "";
    let code = "";
    let message = "";
    while !cur.bad {
        let field = get8(cur);
        if field == 0 {
            break;
        }
        let v = get_cstr(cur);
        if field == 86 {            // 'V': severity, never localized
            severity = v;
        } else if field == 83 {     // 'S': severity, maybe localized
            localized = v;
        } else if field == 67 {     // 'C'
            code = v;
        } else if field == 77 {     // 'M'
            message = v;
        }
    }
    if severity == "" {
        severity = localized;
    }
    if severity == "" {
        severity = "ERROR";
    }
    let s = severity + ": " + message;
    if code != "" {
        s = s + " (SQLSTATE " + code + ")";
    }
    return s;
}

// The SQLSTATE of an error returned by this package, or "" when the
// error did not come from the server (a dial failure, a timeout).
//
//     if pg.sqlstate(e) == "23505" { /* unique_violation */ }
pub fn sqlstate(e: str) -> str {
    let i = strings.rfind(e, "(SQLSTATE ");
    if i < 0 || !strings.has_suffix(e, ")") {
        return "";
    }
    return strings.slice(e, i + 10, len(e) - 1);
}

// Mark the connection unusable. After a timeout the server may still be
// running the query, so it is asked to stop -- from a separate task, on
// a separate connection, as the protocol requires, so the caller gets
// its error now rather than after another dial.
fn break_conn(c: Conn, why: str) {
    if c.broken || c.closed {
        return;
    }
    c.broken = true;
    c.why = why;
    c.mode = 0;
    if why == "timeout" && c.pid != 0 {
        spawn cancel_later(c.cfg, c.pid, c.secret);
    }
    tr_close(c.t);
}

fn cancel_later(cfg: Config, pid: int, secret: int) {
    send_cancel(cfg, pid, secret, until_of(time.mono() + 10000000000));
}

// Returns once the server has read the request (it closes the connection
// then), or the deadline passes.
fn send_cancel(cfg: Config, pid: int, secret: int, deadline: until) {
    if pid == 0 {
        return;
    }
    let tr = open_transport(cfg, deadline);
    guard let t = tr else {
        return;
    }
    let req = be32(16) + be32(80877102) + be32(pid) + be32(secret);
    tr_send(t, req, deadline);
    // The server closes when it has read the request; wait for that
    // rather than racing it with our own close.
    tr_recv(t, 1, deadline);
    tr_close(t);
}

// ---- authentication --------------------------------------------------

fn startup_message(cfg: Config) -> bytes {
    let body = be32(196608) +                   // protocol 3.0
               cstr("user") + cstr(cfg.user) +
               cstr("database") + cstr(cfg.database) +
               // Text results are decoded as UTF-8 str; make the server
               // send UTF-8 whatever the database's own encoding is.
               cstr("client_encoding") + cstr("UTF8");
    if cfg.application_name != "" {
        body = body + cstr("application_name") + cstr(cfg.application_name);
    }
    body = body + b"\x00";
    return be32(len(body) + 4) + body;
}

fn xor_bytes(a: bytes, b: bytes) -> bytes {
    let out = a[..];
    let i = 0;
    while i < len(out) {
        out[i] = out[i] ^ b[i];
        i = i + 1;
    }
    return out;
}

// One SCRAM-SHA-256 exchange (RFC 5802, RFC 7677), as pure functions of
// its inputs, so the published test vector can check it.
pub gc struct Scram {
    client_final: str,
    server_signature: str,   // base64, what the server must prove
}

pub fn scram_client_final(password: str, client_first_bare: str,
                          server_first: str, client_nonce: str)
                          -> result[Scram, str] {
    let nonce = "";
    let salt_b64 = "";
    let iter_s = "";
    for part in strings.split(server_first, ",") {
        if strings.has_prefix(part, "r=") {
            nonce = strings.slice(part, 2, len(part));
        } else if strings.has_prefix(part, "s=") {
            salt_b64 = strings.slice(part, 2, len(part));
        } else if strings.has_prefix(part, "i=") {
            iter_s = strings.slice(part, 2, len(part));
        } else if strings.has_prefix(part, "m=") {
            return err("SCRAM: server requires an unsupported extension");
        }
    }
    // The server's nonce must EXTEND ours. Otherwise this is a replay of
    // some other exchange.
    if !strings.has_prefix(nonce, client_nonce) || len(nonce) <= len(client_nonce) {
        return err("SCRAM: server nonce does not extend the client nonce");
    }
    let sr = encoding.base64_decode(salt_b64);
    guard let salt = sr else {
        return err("SCRAM: bad salt from server");
    }
    let ir = to_int(iter_s);
    guard let iterations = ir else {
        return err("SCRAM: bad iteration count from server");
    }
    // Chosen by the server, and run on a worker thread that cannot be
    // preempted meanwhile. Postgres uses 4096.
    if iterations < 1 || iterations > MAX_SCRAM_ITERATIONS {
        return err("SCRAM: server asked for " + to_str(iterations) +
                   " iterations; the limit is 1000000");
    }

    let kr = crypto.pbkdf2_sha256(to_bytes(password), salt, iterations, 32);
    guard let salted = kr else let e = err_of(kr) {
        return err("SCRAM: " + e);
    }
    let client_key = crypto.hmac_sha256(salted, b"Client Key");
    let stored_key = crypto.sha256(client_key);
    let without_proof = "c=biws,r=" + nonce;      // biws = base64("n,,")
    let auth_message = client_first_bare + "," + server_first + "," +
                       without_proof;
    let client_sig = crypto.hmac_sha256(stored_key, to_bytes(auth_message));
    let proof = xor_bytes(client_key, client_sig);
    let server_key = crypto.hmac_sha256(salted, b"Server Key");
    let server_sig = crypto.hmac_sha256(server_key, to_bytes(auth_message));
    return ok(Scram {
        client_final: without_proof + ",p=" + encoding.base64_encode(proof),
        server_signature: encoding.base64_encode(server_sig)
    });
}

fn has_mechanism(body: bytes, want: str) -> bool {
    let cur = cur_of(body);
    get32(cur);
    while !cur.bad && cur.i < len(body) {
        let m = get_cstr(cur);
        if m == "" {
            return false;
        }
        if m == want {
            return true;
        }
    }
    return false;
}

fn send_raw(c: Conn, b: bytes, deadline: until) -> result[bool, str] {
    let sr = tr_send(c.t, b, deadline);
    guard let n = sr else let e = err_of(sr) {
        return err(e);
    }
    return ok(true);
}

// Runs the startup exchange to the first ReadyForQuery.
fn handshake(c: Conn, deadline: until) -> result[bool, str] {
    let cfg = c.cfg;
    let sr = send_raw(c, startup_message(cfg), deadline);
    guard let s0 = sr else let e = err_of(sr) {
        return err(e);
    }

    // SCRAM state. An AuthenticationOk before the server has proved it
    // knows the password is refused: otherwise a server (or a man in the
    // middle) could skip the proof and be trusted anyway.
    let scram_started = false;
    let scram_verified = false;
    let client_nonce = "";
    let client_first_bare = "";
    let expect_sig = "";

    while true {
        let mr = read_msg(c, deadline);
        guard let m = mr else let e = err_of(mr) {
            return err(e);
        }
        if m.typ == 69 {            // 'E'
            return err(format_error(m.body));
        }
        if m.typ == 78 {            // 'N' notice
            continue;
        }
        if m.typ == 118 {           // 'v' NegotiateProtocolVersion
            continue;
        }
        if m.typ == 83 {            // 'S' ParameterStatus
            let cur = cur_of(m.body);
            let k = get_cstr(cur);
            let v = get_cstr(cur);
            c.params[k] = v;
            continue;
        }
        if m.typ == 75 {            // 'K' BackendKeyData
            let cur = cur_of(m.body);
            c.pid = get32(cur);
            c.secret = get32(cur);
            continue;
        }
        if m.typ == 90 {            // 'Z' ReadyForQuery
            if len(m.body) < 1 {
                return err("protocol error: empty ReadyForQuery");
            }
            c.status = m.body[0];
            return ok(true);
        }
        if m.typ != 82 {            // 'R'
            return err("protocol error: unexpected message " + to_str(m.typ) +
                       " during startup");
        }

        let cur = cur_of(m.body);
        let code = get32(cur);
        if cur.bad {
            return err("protocol error: short authentication message");
        }
        if code == 0 {              // AuthenticationOk
            if scram_started && !scram_verified {
                return err("SCRAM: server accepted the login without " +
                           "proving it knows the password");
            }
            continue;
        }
        if code == 3 || code == 5 {
            if cfg.password == "" {
                return err("server requires a password and the url has none");
            }
            let answer = cfg.password;
            if code == 5 {          // md5(md5(password + user) + salt)
                let salt = get_n(cur, 4);
                if cur.bad {
                    return err("protocol error: short md5 salt");
                }
                let inner = encoding.hex_encode(crypto.md5(to_bytes(cfg.password + cfg.user)));
                answer = "md5" + encoding.hex_encode(crypto.md5(to_bytes(inner) + salt));
            }
            let pr = send_raw(c, msg(112, cstr(answer)), deadline);
            guard let p = pr else let e = err_of(pr) {
                return err(e);
            }
            continue;
        }
        if code == 10 {             // AuthenticationSASL
            if !has_mechanism(m.body, "SCRAM-SHA-256") {
                return err("server offers no SASL mechanism this driver " +
                           "supports (SCRAM-SHA-256)");
            }
            if cfg.password == "" {
                return err("server requires a password and the url has none");
            }
            let nr = crypto.rand(18);
            guard let nb = nr else let e = err_of(nr) {
                return err("SCRAM nonce: " + e);
            }
            client_nonce = encoding.base64_encode(nb);
            // Postgres ignores the SCRAM user name -- it already has the
            // one from the startup message -- and libpq sends it empty.
            client_first_bare = "n=,r=" + client_nonce;
            let first = "n,," + client_first_bare;
            let body = cstr("SCRAM-SHA-256") + be32(len(first)) + to_bytes(first);
            let pr = send_raw(c, msg(112, body), deadline);
            guard let p = pr else let e = err_of(pr) {
                return err(e);
            }
            scram_started = true;
            continue;
        }
        if code == 11 {             // AuthenticationSASLContinue
            if !scram_started || expect_sig != "" {
                return err("protocol error: unexpected SASLContinue");
            }
            let server_first = to_str(m.body[4..]);
            let xr = scram_client_final(cfg.password, client_first_bare,
                                        server_first, client_nonce);
            guard let x = xr else let e = err_of(xr) {
                return err(e);
            }
            expect_sig = x.server_signature;
            let pr = send_raw(c, msg(112, to_bytes(x.client_final)), deadline);
            guard let p = pr else let e = err_of(pr) {
                return err(e);
            }
            continue;
        }
        if code == 12 {             // AuthenticationSASLFinal
            if expect_sig == "" {
                return err("protocol error: unexpected SASLFinal");
            }
            let server_final = to_str(m.body[4..]);
            if server_final != "v=" + expect_sig {
                return err("SCRAM: the server's signature is wrong; it does " +
                           "not know the password");
            }
            scram_verified = true;
            continue;
        }
        return err("unsupported authentication method (code " + to_str(code) +
                   "); supported are SCRAM-SHA-256, md5 and password");
    }
    return err("unreachable");
}

// ---- connecting ------------------------------------------------------

pub fn connect(url: str, deadline: until) -> result[Conn, str] {
    let cr = parse_url(url);
    guard let cfg = cr else let e = err_of(cr) {
        return err(e);
    }
    return connect_config(cfg, deadline);
}

// The deadline bounds the whole connection: the lookup, the TCP connect,
// the TLS handshake and the startup and authentication exchange.
pub fn connect_config(cfg: Config, deadline: until) -> result[Conn, str] {
    let tr = open_transport(cfg, deadline);
    guard let t = tr else let e = err_of(tr) {
        return err(e);
    }
    let params: map[str]str = {};
    let no_notes: [Notification] = [];
    let stmts: map[str]Stmt = {};
    let stmt_close: [int] = [];
    let c = Conn { cfg: cfg, t: t, buf: b"", pos: 0, gen: 0, mtyp: 0,
                   mstart: 0, mlen: 0, lock: make_mutex(),
                   broken: false, why: "", closed: false, pid: 0, secret: 0,
                   status: 0, params: params, in_pool: false, mode: 0,
                   stream_id: 0, server_err: "", result_size: 0,
                   notes: no_notes, notes_dropped: 0, stmts: stmts,
                   w: b"", wn: 0,
                   stmt_next: 0, stmt_tick: 0, stmt_close: stmt_close };
    let hr = handshake(c, deadline);
    guard let h = hr else let e = err_of(hr) {
        tr_close(t);
        return err(e);
    }
    return ok(c);
}

// Ends the session politely (Terminate) and closes the socket. Safe to
// call on a broken or already-closed connection.
pub fn close(c: Conn) {
    mutex_lock(c.lock);
    if !c.closed && !c.broken {
        tr_send(c.t, msg(88, b""), until_of(time.mono() + 1000000000));
        tr_close(c.t);
    }
    c.closed = true;
    mutex_unlock(c.lock);
}

// Is the connection still usable? False once it has been closed or has
// broken; a false Conn only ever returns errors.
pub fn usable(c: Conn) -> bool {
    return !c.closed && !c.broken;
}

// Inside a transaction block (including a failed one that still needs
// ROLLBACK)?
pub fn in_transaction(c: Conn) -> bool {
    return c.status == 84 || c.status == 69;
}

// A server setting reported at startup or after SET: "server_version",
// "TimeZone", "standard_conforming_strings", ...
pub fn server_param(c: Conn, name: str) -> opt[str] {
    let v: opt[str] = none;
    mutex_lock(c.lock);
    if has(c.params, name) {
        v = some(c.params[name]);
    }
    mutex_unlock(c.lock);
    return v;
}

fn check_usable(c: Conn, deadline: until) -> result[bool, str] {
    if c.closed {
        return err("connection is closed");
    }
    if c.broken {
        return err("connection is broken: " + c.why);
    }
    if c.mode == 1 {
        return err("connection is busy: a streamed result is still open " +
                   "(read it to the end, or pg.stream_close)");
    }
    if c.mode == 2 {
        return err("connection is busy: COPY FROM STDIN is in progress " +
                   "(pg.copy_in_end or pg.copy_in_abort)");
    }
    if c.mode == 3 {
        return err("connection is busy: COPY TO STDOUT is in progress " +
                   "(read it to the end with pg.copy_out_next)");
    }
    // Checked before a byte is written: a deadline that has already
    // passed should fail the call, not break a healthy connection.
    if until_hit(deadline) {
        return err("timeout");
    }
    return ok(true);
}

// ---- query parameters ------------------------------------------------

pub fn arg_text(s: str) -> Arg {
    return Arg { is_null: false, binary: false, data: to_bytes(s) };
}

pub fn arg_int(n: int) -> Arg {
    return Arg { is_null: false, binary: false, data: to_bytes(to_str(n)) };
}

// Sent as the shortest text that reads back as exactly this float:
// to_str's six significant digits would round it.
pub fn arg_float(x: float) -> Arg {
    return Arg { is_null: false, binary: false,
                 data: to_bytes(strings.from_float(x)) };
}

pub fn arg_bool(b: bool) -> Arg {
    let s = "false";
    if b {
        s = "true";
    }
    return Arg { is_null: false, binary: false, data: to_bytes(s) };
}

// Sent in binary, so any byte values -- NULs included -- arrive intact.
// For a bytea column.
pub fn arg_bytes(b: bytes) -> Arg {
    return Arg { is_null: false, binary: true, data: b };
}

pub fn arg_null() -> Arg {
    return Arg { is_null: true, binary: false, data: b"" };
}

// An instant for a timestamptz parameter, as RFC 3339 in UTC. Postgres
// keeps microseconds: a finer fraction is rounded by the server.
pub fn arg_time(t: timez.Time) -> Arg {
    return Arg { is_null: false, binary: false, data: to_bytes(t.rfc3339_nano()) };
}


// A decimal for a numeric parameter, as its exact text: no float on the
// way, so 0.1 arrives as 0.1.
pub fn arg_decimal(d: decimal.Decimal) -> Arg {
    return Arg { is_null: false, binary: false, data: to_bytes(decimal.format(d)) };
}


// ---- running queries -------------------------------------------------

// Rows affected, from a command tag: the last word when it is a number.
// "INSERT 0 3" -> 3, "UPDATE 2" -> 2, "CREATE TABLE" -> 0.
fn tag_count(tag: str) -> int {
    let sp = strings.rfind(tag, " ");
    if sp < 0 {
        return 0;
    }
    return to_int(strings.slice(tag, sp + 1, len(tag))) ?? 0;
}

fn empty_rows() -> Rows {
    let cols: [str] = [];
    let types: [int] = [];
    let chunks: [bytes] = [];
    let locs: [int] = [];
    let lens: [int] = [];
    return Rows { columns: cols, types: types, binary_results: false, count: 0,
                  affected: 0,
                  tag: "", chunks: chunks, locs: locs, lens: lens,
                  chunk_gen: -1, stream: 0, done: true };
}

// Empties the cell storage in place. Popping rather than allocating new
// lists: a stream calls this once per row, and fresh lists per row were
// garbage the collector does not count (list storage is not GC bytes),
// so a streamed million rows grew to 600MB before anything collected.
fn clear_cells(rows: Rows) {
    while len(rows.locs) > 0 {
        pop(rows.locs);
        pop(rows.lens);
    }
    while len(rows.chunks) > 0 {
        pop(rows.chunks);
    }
    rows.count = 0;
    rows.chunk_gen = -1;
}

// Records the DataRow next_msg just read, in place. Returns "" or what
// was wrong with it.
fn add_row(rows: Rows, c: Conn) -> str {
    let b = c.buf;
    let i = c.mstart;
    let end = c.mstart + c.mlen;
    let ncols = len(rows.columns);
    if c.mlen < 2 {
        return "protocol error: malformed DataRow";
    }
    let n = rd16(b, i);
    if n != ncols {
        return "protocol error: row has " + to_str(n) + " fields, expected " +
               to_str(ncols);
    }
    if rows.chunk_gen != c.gen {
        push(rows.chunks, b);
        rows.chunk_gen = c.gen;
    }
    let base = (len(rows.chunks) - 1) * 4294967296;
    i = i + 2;
    let k = 0;
    while k < n {
        if i + 4 > end {
            return "protocol error: malformed DataRow";
        }
        let flen = rd32(b, i);
        i = i + 4;
        if flen == -1 {
            push(rows.locs, 0);
            push(rows.lens, -1);
        } else {
            if flen < 0 || i + flen > end {
                return "protocol error: malformed DataRow";
            }
            push(rows.locs, base + i);
            push(rows.lens, flen);
            i = i + flen;
        }
        k = k + 1;
    }
    if i != end {
        return "protocol error: malformed DataRow";
    }
    rows.count = rows.count + 1;
    return "";
}

// ---- the message loop -------------------------------------------------
//
// step() reads server messages for the exchange in progress until one
// the caller asked to stop at, or ReadyForQuery, which always ends it.
// A server error does not end it -- the server follows one with
// ReadyForQuery -- so the first is kept in c.server_err for the caller.

let EV_READY = 0;       // ReadyForQuery read; the exchange is over
let EV_ROW = 1;         // a DataRow was added to rows
let EV_DESC = 2;        // RowDescription read
let EV_NODATA = 3;      // NoData: the statement returns no rows
let EV_COPY_IN = 4;     // CopyInResponse
let EV_COPY_OUT = 5;    // CopyOutResponse
let EV_COPY_DATA = 6;   // CopyData; its body is msg_body(c)

let STOP_ROW = 1;
let STOP_DESC = 2;
let STOP_COPY = 4;

fn keep_err(c: Conn, e: str) {
    if c.server_err == "" {
        c.server_err = e;
    }
}

fn parse_notification(c: Conn) {
    let cur = cur_of(msg_body(c));
    let pid = get32(cur);
    let channel = get_cstr(cur);
    let payload = get_cstr(cur);
    if cur.bad {
        return;
    }
    if len(c.notes) >= MAX_NOTIFICATIONS {
        c.notes = c.notes[1..];
        c.notes_dropped = c.notes_dropped + 1;
    }
    push(c.notes, Notification { pid: pid, channel: channel, payload: payload });
}

// `synced`: whether the exchange was sent with Sync (extended protocol),
// which changes how an unwanted COPY FROM STDIN has to be refused.
fn step(c: Conn, rows: Rows, stop: int, synced: bool, deadline: until)
        -> result[int, str] {
    while true {
        let ne = next_msg(c, deadline);
        if ne != "" {
            return err(ne);
        }
        let t = c.mtyp;
        if t == 68 {                // 'D' DataRow: the hot path, no copy
            let bad = add_row(rows, c);
            if bad != "" {
                return err(bad);
            }
            c.result_size = c.result_size + c.mlen;
            if c.result_size > MAX_RESULT && rows.stream == 0 {
                return err("result exceeds the 256 MiB limit; read it with " +
                           "pg.stream");
            }
            if (stop & STOP_ROW) != 0 {
                return ok(EV_ROW);
            }
            continue;
        }
        if t == 100 {               // 'd' CopyData
            if (stop & STOP_COPY) != 0 {
                return ok(EV_COPY_DATA);
            }
            continue;
        }
        // A body is copied out of c.buf only for the messages read
        // below; BindComplete, ParseComplete and the like have none
        // worth a copy, and ReadyForQuery's one byte is read in place.
        if t == 84 {                // 'T' RowDescription
            let cur = cur_of(msg_body(c));
            let n = get16(cur);
            let cols: [str] = [];
            let types: [int] = [];
            let has_binary = false;
            let k = 0;
            while k < n && !cur.bad {
                push(cols, get_cstr(cur));
                get32(cur);         // table OID
                get16(cur);         // column attribute number
                let oid = get32(cur);
                push(types, oid);
                get16(cur);         // type size
                get32(cur);         // type modifier
                let fmt = get16(cur);
                if fmt != 0 && (fmt != 1 || !binary_ok(oid)) {
                    return err("protocol error: unexpected format " +
                               to_str(fmt) + " for a " + type_name(oid) +
                               " column");
                }
                if fmt == 1 {
                    has_binary = true;
                }
                k = k + 1;
            }
            if cur.bad {
                return err("protocol error: malformed RowDescription");
            }
            // With several statements (exec) each result replaces the
            // last; only the final one is kept.
            rows.columns = cols;
            rows.types = types;
            rows.binary_results = has_binary;
            clear_cells(rows);
            if (stop & STOP_DESC) != 0 {
                return ok(EV_DESC);
            }
        } else if t == 110 {        // 'n' NoData
            if (stop & STOP_DESC) != 0 {
                return ok(EV_NODATA);
            }
        } else if t == 67 {         // 'C' CommandComplete
            let cur = cur_of(msg_body(c));
            rows.tag = get_cstr(cur);
            rows.affected = tag_count(rows.tag);
            if rows.tag == "DEALLOCATE ALL" || rows.tag == "DISCARD ALL" {
                forget_stmts(c);
            }
        } else if t == 69 {         // 'E' ErrorResponse
            keep_err(c, format_error(msg_body(c)));
        } else if t == 90 {         // 'Z' ReadyForQuery
            if c.mlen < 1 {
                return err("protocol error: empty ReadyForQuery");
            }
            c.status = c.buf[c.mstart];
            return ok(EV_READY);
        } else if t == 71 {         // 'G' CopyInResponse
            if (stop & STOP_COPY) != 0 {
                return ok(EV_COPY_IN);
            }
            // Not asked for. CopyFail ends the COPY with an error; after
            // an extended-protocol query the server ignored our earlier
            // Sync while in copy mode, so it needs another.
            let out = msg(102, cstr("COPY FROM STDIN needs pg.copy_from"));
            if synced {
                out = out + msg(83, b"");
            }
            let sr = send_raw(c, out, deadline);
            guard let sent = sr else let e = err_of(sr) {
                return err(e);
            }
        } else if t == 72 {         // 'H' CopyOutResponse
            if (stop & STOP_COPY) != 0 {
                return ok(EV_COPY_OUT);
            }
            // Not asked for: the data is skipped, and the call fails.
            keep_err(c, "COPY TO STDOUT needs pg.copy_to");
        } else if t == 65 {         // 'A' NotificationResponse
            parse_notification(c);
        } else if t == 83 {         // 'S' ParameterStatus, after SET
            let cur = cur_of(msg_body(c));
            let k = get_cstr(cur);
            let v = get_cstr(cur);
            c.params[k] = v;
        } else if t == 49 || t == 50 || t == 51 || t == 73 || t == 78 ||
                  t == 99 || t == 116 {
            // '1' ParseComplete, '2' BindComplete, '3' CloseComplete,
            // 'I' EmptyQueryResponse, 'N' notice, 'c' CopyDone,
            // 't' ParameterDescription.
        } else {
            return err("protocol error: unexpected message " + to_str(t));
        }
    }
    return err("unreachable");
}

// Drives step() to ReadyForQuery, then fails with the server's error if
// there was one.
fn to_ready(c: Conn, rows: Rows, synced: bool, deadline: until)
            -> result[bool, str] {
    while true {
        let sr = step(c, rows, 0, synced, deadline);
        guard let ev = sr else let e = err_of(sr) {
            return err(e);
        }
        if ev == EV_READY {
            if c.server_err != "" {
                return err(c.server_err);
            }
            return ok(true);
        }
    }
    return err("unreachable");
}

// Starts an exchange: resets its state and sends `out`. Status 0 marks
// "no ReadyForQuery read yet", which fail() uses to tell a clean server
// error from a stream left mid-message.
fn begin(c: Conn, out: bytes, deadline: until) -> result[bool, str] {
    c.status = 0;
    c.server_err = "";
    c.result_size = 0;
    return send_raw(c, out, deadline);
}

// The error path of every call. A failure while an exchange is on the
// wire leaves the stream at an unknown offset, so the connection is
// broken rather than reused. A server error is not such a failure: its
// ReadyForQuery has been read, the stream is back at a boundary, and
// the connection is fine.
fn fail(c: Conn, e: str, status_before: int) -> str {
    if c.status == 0 {
        break_conn(c, e);
        c.status = status_before;
    }
    c.mode = 0;
    return e;
}

fn extended(sql: str, args: [Arg]) -> bytes {
    return extended_named("", true, sql, args);
}

// Parse (unless the named statement is already prepared), Bind, Describe,
// Execute, Sync. "" is the unnamed statement, parsed every time.
fn extended_named(name: str, parse: bool, sql: str, args: [Arg]) -> bytes {
    let formats = be16(len(args));
    let values = be16(len(args));
    for a in args {
        if a.binary {
            formats = formats + be16(1);
        } else {
            formats = formats + be16(0);
        }
        if a.is_null {
            values = values + be32(-1);
        } else {
            values = values + be32(len(a.data)) + a.data;
        }
    }
    let out = b"";
    if parse {
        out = msg(80, cstr(name) + cstr(sql) + be16(0));        // Parse
    }
    return out +
           msg(66, cstr("") + cstr(name) + formats + values +   // Bind
               be16(0)) +                                       //   text results
           msg(68, b"P" + cstr("")) +                           // Describe portal
           msg(69, cstr("") + be32(0)) +                        // Execute, all rows
           msg(83, b"");                                        // Sync
}

// The server dropped every prepared statement of this session: forget
// them, so none is used and fails -- inside a transaction that failure
// would abort it, where no retry can help.
fn forget_stmts(c: Conn) {
    let no_stmts: map[str]Stmt = {};
    let none_closing: [int] = [];
    c.stmts = no_stmts;
    c.stmt_close = none_closing;
}

fn stmt_name(n: int) -> str {
    return "s" + to_str(n);
}

// Close messages for the statements queued to go. Closing one the server
// never created is not an error, so a failed first use can queue its
// name without knowing whether Parse got that far.

// Forgets sql's statement and queues it to be closed.
fn drop_stmt(c: Conn, sql: str) {
    if has(c.stmts, sql) {
        push(c.stmt_close, c.stmts[sql].n);
        del(c.stmts, sql);
    }
}

// Whether a cached statement's failure means the statement, not the
// query, went bad: the server dropped it (DISCARD ALL, DEALLOCATE), or a
// schema change altered what it returns.
fn stale_stmt(e: str) -> bool {
    let st = sqlstate(e);
    return st == "26000" || st == "0A000";
}

// ---- a query's messages, written into the connection's buffer ----
//
// The extended-protocol messages of a query (Parse, Bind, Describe,
// Execute, Sync) used to be built by concatenation: every field a fresh
// bytes (to_be, then a slice of it), every message two more. That was
// about sixty of the ~115 allocations one cached pool_query made. They
// are written into c.w instead, a buffer the connection keeps and grows,
// and leave as one slice.

fn w_reset(c: Conn) {
    c.wn = 0;
}

fn w_need(c: Conn, n: int) {
    if c.wn + n <= len(c.w) {
        return;
    }
    let cap = len(c.w) * 2;
    if cap < 512 {
        cap = 512;
    }
    while cap < c.wn + n {
        cap = cap * 2;
    }
    let nb = to_bytes(strings.repeat(" ", cap));
    let i = 0;
    while i < c.wn {
        nb[i] = c.w[i];
        i = i + 1;
    }
    c.w = nb;
}

fn w_u8(c: Conn, v: int) {
    w_need(c, 1);
    c.w[c.wn] = v & 255;
    c.wn = c.wn + 1;
}

fn w_be16(c: Conn, v: int) {
    w_need(c, 2);
    c.w[c.wn] = (v >> 8) & 255;
    c.w[c.wn + 1] = v & 255;
    c.wn = c.wn + 2;
}

fn w_put32(c: Conn, at: int, v: int) {
    c.w[at] = (v >> 24) & 255;
    c.w[at + 1] = (v >> 16) & 255;
    c.w[at + 2] = (v >> 8) & 255;
    c.w[at + 3] = v & 255;
}

fn w_be32(c: Conn, v: int) {
    w_need(c, 4);
    w_put32(c, c.wn, v);
    c.wn = c.wn + 4;
}

fn w_bytes(c: Conn, b: bytes) {
    let n = len(b);
    w_need(c, n);
    let i = 0;
    while i < n {
        c.w[c.wn + i] = b[i];
        i = i + 1;
    }
    c.wn = c.wn + n;
}

fn w_cstr(c: Conn, s: str) {
    if len(s) > 0 {
        w_bytes(c, to_bytes(s));
    }
    w_u8(c, 0);
}

// Opens a message of type typ; w_close fills in its length.
fn w_open(c: Conn, typ: int) -> int {
    let at = c.wn;
    w_u8(c, typ);
    w_be32(c, 0);
    return at;
}

fn w_close(c: Conn, at: int) {
    w_put32(c, at + 1, c.wn - at - 1);
}

// Close messages for the statements drop_stmt queued.
fn w_closes(c: Conn) {
    for n in c.stmt_close {
        let at = w_open(c, 67);                 // Close
        w_u8(c, 83);                            //   a statement ('S')
        w_cstr(c, stmt_name(n));
        w_close(c, at);
    }
    if len(c.stmt_close) > 0 {
        let none_left: [int] = [];
        c.stmt_close = none_left;
    }
}

// The same messages extended_named builds, into c.w. describe: ask for
// the RowDescription (a cached statement already has its columns).
fn w_query(c: Conn, name_b: bytes, parse: bool, describe: bool, sql: str,
           args: [Arg], fmts: bytes) {
    if parse {
        let pa = w_open(c, 80);                 // Parse
        w_bytes(c, name_b);
        w_u8(c, 0);
        w_cstr(c, sql);
        w_be16(c, 0);
        w_close(c, pa);
    }
    let at = w_open(c, 66);                     // Bind
    w_u8(c, 0);                                 //   unnamed portal
    w_bytes(c, name_b);
    w_u8(c, 0);
    w_be16(c, len(args));
    for a in args {
        if a.binary {
            w_be16(c, 1);
        } else {
            w_be16(c, 0);
        }
    }
    w_be16(c, len(args));
    for a in args {
        if a.is_null {
            w_be32(c, -1);
        } else {
            w_be32(c, len(a.data));
            w_bytes(c, a.data);
        }
    }
    w_bytes(c, fmts);                           //   result formats
    w_close(c, at);
    if describe {
        let d = w_open(c, 68);                  // Describe portal
        w_u8(c, 80);
        w_u8(c, 0);
        w_close(c, d);
    }
    let e = w_open(c, 69);                      // Execute, all rows
    w_u8(c, 0);
    w_be32(c, 0);
    w_close(c, e);
    let y = w_open(c, 83);                      // Sync
    w_close(c, y);
}

fn copy_strs(xs: [str]) -> [str] {
    let out: [str] = [];
    for x in xs {
        push(out, x);
    }
    return out;
}

fn copy_ints(xs: [int]) -> [int] {
    let out: [int] = [];
    for x in xs {
        push(out, x);
    }
    return out;
}

// These types have a compact binary representation that can be read
// without allocating and parsing their text form. Keep other types in
// text so getters retain their existing behavior.
fn binary_ok(oid: int) -> bool {
    return oid == 20 || oid == 21 || oid == 23 || oid == 16 || oid == 17;
}

// One format code per result column when at least one supported type can
// be sent in binary; otherwise an empty format list means all text.
fn result_formats(types: [int]) -> bytes {
    let any = false;
    for t in types {
        if binary_ok(t) {
            any = true;
        }
    }
    if !any {
        return be16(0);
    }
    let out = be16(len(types));
    for t in types {
        if binary_ok(t) {
            out = out + be16(1);
        } else {
            out = out + be16(0);
        }
    }
    return out;
}

// One extended-protocol exchange for query(). With the cache on, sql runs
// as a named statement, prepared in the same round trip on first use.
fn query_once(c: Conn, sql: str, args: [Arg], before: int, deadline: until)
              -> result[Rows, str] {
    let rows = empty_rows();
    w_reset(c);
    w_closes(c);
    let cached = false;
    let fresh = false;
    if c.cfg.statement_cache > 0 {
        c.stmt_tick = c.stmt_tick + 1;
        let no_cols: [str] = [];
        let no_types: [int] = [];
        let st = Stmt { n: 0, name: "", used: 0, name_b: b"", fmts: b"",
                        cols: no_cols,
                        types: no_types, described: false };
        if has(c.stmts, sql) {
            st = c.stmts[sql];
            cached = true;
        } else {
            if len(c.stmts) >= c.cfg.statement_cache {
                let oldest = "";
                let at = -1;
                for k, v in c.stmts {
                    if at < 0 || v.used < at {
                        at = v.used;
                        oldest = k;
                    }
                }
                drop_stmt(c, oldest);
                w_closes(c);
            }
            let name = stmt_name(c.stmt_next);
            st = Stmt { n: c.stmt_next, name: name, used: 0, name_b: to_bytes(name),
                        fmts: b"",
                        cols: no_cols, types: no_types, described: false };
            c.stmt_next = c.stmt_next + 1;
            c.stmts[sql] = st;
            fresh = true;
        }
        st.used = c.stmt_tick;
        let describe = !st.described;
        if !describe {
            // The columns cannot change under a prepared statement: a
            // schema change that alters them fails the run with 0A000,
            // which drops the statement and retries (query).
            rows.columns = copy_strs(st.cols);
            rows.types = copy_ints(st.types);
            rows.binary_results = len(st.fmts) > 2;
        }
        let fmts = st.fmts;
        if len(fmts) == 0 {
            fmts = be16(0);                     // first run: text results
        }
        w_query(c, st.name_b, fresh, describe, sql, args, fmts);
        let br = begin(c, c.w[0..c.wn], deadline);
        guard let b = br else let e = err_of(br) {
            if fresh {
                drop_stmt(c, sql);
            }
            return err(fail(c, e, before));
        }
        let rr = to_ready(c, rows, true, deadline);
        guard let r = rr else let e = err_of(rr) {
            if fresh || (cached && stale_stmt(e)) {
                drop_stmt(c, sql);
            }
            return err(fail(c, e, before));
        }
        if describe {
            st.cols = copy_strs(rows.columns);
            st.types = copy_ints(rows.types);
            st.described = true;
        }
        if len(st.fmts) == 0 && len(rows.types) > 0 {
            st.fmts = result_formats(rows.types);
        }
        return ok(rows);
    }
    w_query(c, b"", true, true, sql, args, be16(0));
    let br = begin(c, c.w[0..c.wn], deadline);
    guard let b = br else let e = err_of(br) {
        return err(fail(c, e, before));
    }
    let rr = to_ready(c, rows, true, deadline);
    guard let r = rr else let e = err_of(rr) {
        return err(fail(c, e, before));
    }
    return ok(rows);
}

fn check_args(args: [Arg]) -> str {
    if len(args) > 65535 {
        return "too many parameters: " + to_str(len(args)) +
               " (the protocol allows 65535)";
    }
    return "";
}

// Runs one query with parameters ($1, $2, ...) through the extended
// protocol: the values travel separately from the SQL text, so they can
// never be parsed as SQL. Returns every row, buffered; for a result too
// big to hold at once, use stream().
pub fn query(c: Conn, sql: str, args: [Arg], deadline: until)
             -> result[Rows, str] {
    mutex_lock(c.lock);
    let ur = check_usable(c, deadline);
    guard let u = ur else let e = err_of(ur) {
        mutex_unlock(c.lock);
        return err(e);
    }
    let ae = check_args(args);
    if ae != "" {
        mutex_unlock(c.lock);
        return err(ae);
    }
    let before = c.status;
    let r = query_once(c, sql, args, before, deadline);
    // A cached statement the server no longer has, or whose result type
    // changed, is re-prepared and the query run once more -- but only
    // outside a transaction: inside one, the error has already aborted
    // it, and a retry would only fail with 25P02.
    guard let rows = r else let e = err_of(r) {
        if before == 73 && usable(c) && c.status == 73 && stale_stmt(e) &&
           c.cfg.statement_cache > 0 {
            r = query_once(c, sql, args, before, deadline);
        }
        mutex_unlock(c.lock);
        return r;
    }
    mutex_unlock(c.lock);
    return ok(rows);
}

// Runs SQL with no parameters through the simple protocol, which accepts
// several statements separated by semicolons -- a migration, a schema.
// Returns the rows affected by the last statement. Rows a statement
// returns are read and discarded.
//
// Never build `sql` from untrusted input: use query() and parameters.
pub fn exec(c: Conn, sql: str, deadline: until) -> result[int, str] {
    mutex_lock(c.lock);
    let ur = check_usable(c, deadline);
    guard let u = ur else let e = err_of(ur) {
        mutex_unlock(c.lock);
        return err(e);
    }
    let before = c.status;
    let rows = empty_rows();
    let br = begin(c, msg(81, cstr(sql)), deadline);
    guard let b = br else let e = err_of(br) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    let rr = to_ready(c, rows, false, deadline);
    guard let r = rr else let e = err_of(rr) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    mutex_unlock(c.lock);
    return ok(rows.affected);
}

// ---- streamed results --------------------------------------------------
//
//     guard let rows = pg.stream(c, "SELECT id, body FROM events", [], dl) else |e| { ... }
//     while true {
//         guard let more = pg.next_row(c, rows, dl) else |e| { ... }
//         if !more { break; }
//         handle(pg.get_int(rows, 0, 0), pg.get_text(rows, 0, 1));
//     }
//
// The result is read one row at a time, so memory stays at one row (and
// one receive buffer) however large it is, and the server is held back
// by TCP flow control rather than the client buffering ahead. Each
// next_row replaces the row in `rows`: read it at index 0. The
// connection serves nothing else until the last row has been read or
// stream_close is called.

pub fn stream(c: Conn, sql: str, args: [Arg], deadline: until)
              -> result[Rows, str] {
    mutex_lock(c.lock);
    let ur = check_usable(c, deadline);
    guard let u = ur else let e = err_of(ur) {
        mutex_unlock(c.lock);
        return err(e);
    }
    let ae = check_args(args);
    if ae != "" {
        mutex_unlock(c.lock);
        return err(ae);
    }
    let before = c.status;
    let rows = empty_rows();
    let br = begin(c, extended(sql, args), deadline);
    guard let b = br else let e = err_of(br) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    let sr = step(c, rows, STOP_DESC, true, deadline);
    guard let ev = sr else let e = err_of(sr) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    if ev == EV_DESC {
        c.stream_id = c.stream_id + 1;
        c.mode = 1;
        rows.stream = c.stream_id;
        rows.done = false;
        mutex_unlock(c.lock);
        return ok(rows);
    }
    // No rows to stream (an INSERT), or an error before any: finish now.
    let rr = to_ready(c, rows, true, deadline);
    guard let r = rr else let e = err_of(rr) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    mutex_unlock(c.lock);
    return ok(rows);
}

fn is_open_stream(c: Conn, rows: Rows) -> bool {
    return c.mode == 1 && rows.stream == c.stream_id && !rows.done;
}

// Reads the next row of a stream into `rows` (at index 0). Returns false
// once there are no more; rows.affected and rows.tag are set then.
pub fn next_row(c: Conn, rows: Rows, deadline: until) -> result[bool, str] {
    mutex_lock(c.lock);
    if rows.done {
        mutex_unlock(c.lock);
        return ok(false);
    }
    if c.closed || c.broken || !is_open_stream(c, rows) {
        mutex_unlock(c.lock);
        return err("the stream is no longer open on this connection");
    }
    clear_cells(rows);
    let sr = step(c, rows, STOP_ROW, true, deadline);
    guard let ev = sr else let e = err_of(sr) {
        rows.done = true;
        let fe = fail(c, e, 0);
        mutex_unlock(c.lock);
        return err(fe);
    }
    if ev == EV_ROW {
        mutex_unlock(c.lock);
        return ok(true);
    }
    rows.done = true;
    c.mode = 0;
    let se = c.server_err;
    mutex_unlock(c.lock);
    if se != "" {
        return err(se);
    }
    return ok(false);
}

// Ends a stream early. The server is asked to cancel the query first --
// and that request is seen through before the rest is drained, so it can
// never land on a LATER query on this connection -- then whatever it had
// already sent is read and dropped. The connection is then free.
pub fn stream_close(c: Conn, rows: Rows, deadline: until) -> result[bool, str] {
    mutex_lock(c.lock);
    if rows.done || !is_open_stream(c, rows) {
        rows.done = true;
        mutex_unlock(c.lock);
        return ok(true);
    }
    send_cancel(c.cfg, c.pid, c.secret, deadline);
    while true {
        clear_cells(rows);
        let sr = step(c, rows, STOP_ROW, true, deadline);
        guard let ev = sr else let e = err_of(sr) {
            rows.done = true;
            let fe = fail(c, e, 0);
            mutex_unlock(c.lock);
            return err(fe);
        }
        if ev == EV_READY {
            break;
        }
    }
    clear_cells(rows);
    rows.done = true;
    c.mode = 0;
    c.server_err = "";      // 57014 query_canceled, which was the point
    mutex_unlock(c.lock);
    return ok(true);
}

// ---- COPY ----------------------------------------------------------------
//
// COPY ... FROM STDIN loads data in COPY's text or CSV format; COPY ... TO
// STDOUT dumps it. The one-call forms buffer; the start/send/end and
// start/next forms stream.

fn copy_start(c: Conn, sql: str, want: int, deadline: until)
              -> result[bool, str] {
    mutex_lock(c.lock);
    let ur = check_usable(c, deadline);
    guard let u = ur else let e = err_of(ur) {
        mutex_unlock(c.lock);
        return err(e);
    }
    let before = c.status;
    let rows = empty_rows();
    let br = begin(c, msg(81, cstr(sql)), deadline);
    guard let b = br else let e = err_of(br) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    let sr = step(c, rows, STOP_COPY, false, deadline);
    guard let ev = sr else let e = err_of(sr) {
        let fe = fail(c, e, before);
        mutex_unlock(c.lock);
        return err(fe);
    }
    if ev == want {
        c.mode = 2;
        if want == EV_COPY_OUT {
            c.mode = 3;
        }
        mutex_unlock(c.lock);
        return ok(true);
    }
    // The statement was not the kind of COPY asked for.
    let wrong = "not a COPY ... FROM STDIN statement";
    if want == EV_COPY_OUT {
        wrong = "not a COPY ... TO STDOUT statement";
    }
    if ev == EV_COPY_IN {
        let fr = send_raw(c, msg(102, cstr(wrong)), deadline);
        guard let f = fr else let e = err_of(fr) {
            let fe = fail(c, e, before);
            mutex_unlock(c.lock);
            return err(fe);
        }
    }
    if ev == EV_READY {
        // already over: a statement that failed, or ran without COPY
        let se = c.server_err;
        mutex_unlock(c.lock);
        if se != "" {
            return err(se);
        }
        return err(wrong);
    }
    // Drain to ReadyForQuery. Only a connection that broke doing so
    // reports that failure; otherwise the answer is still `wrong`.
    let rr = to_ready(c, rows, false, deadline);
    if let _r = rr { } else let e = err_of(rr) {
        if c.status == 0 {
            let fe = fail(c, e, before);
            mutex_unlock(c.lock);
            return err(fe);
        }
    }
    mutex_unlock(c.lock);
    return err(wrong);
}

// Starts COPY ... FROM STDIN. Send data with copy_in_send, then finish
// with copy_in_end -- or copy_in_abort, which rolls the COPY back.
pub fn copy_in_start(c: Conn, sql: str, deadline: until) -> result[bool, str] {
    return copy_start(c, sql, EV_COPY_IN, deadline);
}

// Sends COPY data. It need not end on a row boundary; the server
// reassembles it. An error in the data is reported by copy_in_end.
pub fn copy_in_send(c: Conn, data: bytes, deadline: until) -> result[bool, str] {
    mutex_lock(c.lock);
    if c.closed || c.broken || c.mode != 2 {
        mutex_unlock(c.lock);
        return err("no COPY FROM STDIN in progress on this connection");
    }
    let off = 0;
    while off < len(data) {
        let end = off + COPY_CHUNK;
        if end > len(data) {
            end = len(data);
        }
        let sr = send_raw(c, msg(100, data[off..end]), deadline);
        guard let s = sr else let e = err_of(sr) {
            let fe = fail(c, e, 0);
            mutex_unlock(c.lock);
            return err(fe);
        }
        off = end;
    }
    mutex_unlock(c.lock);
    return ok(true);
}

fn copy_in_finish(c: Conn, done: bytes, deadline: until) -> result[int, str] {
    mutex_lock(c.lock);
    if c.closed || c.broken || c.mode != 2 {
        mutex_unlock(c.lock);
        return err("no COPY FROM STDIN in progress on this connection");
    }
    let rows = empty_rows();
    let sr = send_raw(c, done, deadline);
    guard let s = sr else let e = err_of(sr) {
        let fe = fail(c, e, 0);
        mutex_unlock(c.lock);
        return err(fe);
    }
    let rr = to_ready(c, rows, false, deadline);
    guard let r = rr else let e = err_of(rr) {
        let fe = fail(c, e, 0);
        mutex_unlock(c.lock);
        return err(fe);
    }
    c.mode = 0;
    mutex_unlock(c.lock);
    return ok(rows.affected);
}

// Ends the COPY. Returns the number of rows loaded, or the server's
// error about the data -- in which case nothing was loaded.
pub fn copy_in_end(c: Conn, deadline: until) -> result[int, str] {
    return copy_in_finish(c, msg(99, b""), deadline);
}

// Abandons the COPY: the server discards everything sent. Ok once the
// server has confirmed; its "COPY from stdin failed" is the expected
// answer, not an error.
pub fn copy_in_abort(c: Conn, reason: str, deadline: until) -> result[bool, str] {
    let r = copy_in_finish(c, msg(102, cstr(reason)), deadline);
    guard let n = r else let e = err_of(r) {
        if sqlstate(e) == "57014" {
            return ok(true);
        }
        return err(e);
    }
    return ok(true);
}

// COPY ... FROM STDIN in one call. Returns the rows loaded.
//
//     pg.copy_from(c, "COPY users (id, email) FROM STDIN (FORMAT csv)",
//                  to_bytes("1,a@example.com\n2,b@example.com\n"), dl)
pub fn copy_from(c: Conn, sql: str, data: bytes, deadline: until)
                 -> result[int, str] {
    let sr = copy_in_start(c, sql, deadline);
    guard let s = sr else let e = err_of(sr) {
        return err(e);
    }
    let dr = copy_in_send(c, data, deadline);
    guard let d = dr else let e = err_of(dr) {
        return err(e);
    }
    return copy_in_end(c, deadline);
}

// Starts COPY ... TO STDOUT. Read it with copy_out_next.
pub fn copy_out_start(c: Conn, sql: str, deadline: until) -> result[bool, str] {
    return copy_start(c, sql, EV_COPY_OUT, deadline);
}

// The next piece of COPY output -- in text and CSV formats, one row --
// or none when it is complete.
pub fn copy_out_next(c: Conn, deadline: until) -> result[opt[bytes], str] {
    mutex_lock(c.lock);
    if c.closed || c.broken || c.mode != 3 {
        mutex_unlock(c.lock);
        return err("no COPY TO STDOUT in progress on this connection");
    }
    let rows = empty_rows();
    let sr = step(c, rows, STOP_COPY, false, deadline);
    guard let ev = sr else let e = err_of(sr) {
        let fe = fail(c, e, 0);
        mutex_unlock(c.lock);
        return err(fe);
    }
    if ev == EV_COPY_DATA {
        let piece = msg_body(c);
        mutex_unlock(c.lock);
        return ok(some(piece));
    }
    if ev != EV_READY {
        let fe = fail(c, "protocol error: unexpected COPY message", 0);
        mutex_unlock(c.lock);
        return err(fe);
    }
    c.mode = 0;
    let se = c.server_err;
    mutex_unlock(c.lock);
    if se != "" {
        return err(se);
    }
    let none_left: opt[bytes] = none;
    return ok(none_left);
}

// COPY ... TO STDOUT in one call, buffered (up to the 256 MiB result
// limit; stream a larger one with copy_out_start / copy_out_next).
pub fn copy_to(c: Conn, sql: str, deadline: until) -> result[bytes, str] {
    let sr = copy_out_start(c, sql, deadline);
    guard let s = sr else let e = err_of(sr) {
        return err(e);
    }
    let parts: [bytes] = [];
    let size = 0;
    while true {
        let nr = copy_out_next(c, deadline);
        guard let piece = nr else let e = err_of(nr) {
            return err(e);
        }
        guard let p = piece else {
            break;
        }
        size = size + len(p);
        if size > MAX_RESULT {
            mutex_lock(c.lock);
            break_conn(c, "COPY output exceeds the 256 MiB limit");
            mutex_unlock(c.lock);
            return err("COPY output exceeds the 256 MiB limit; read it " +
                       "with pg.copy_out_next");
        }
        push(parts, p);
    }
    return ok(concat_parts(parts));
}

// ---- LISTEN / NOTIFY -----------------------------------------------------
//
// Notifications arrive whenever the server has one, including in the
// middle of other results; they are queued on the connection and handed
// out by wait_notification. LISTEN on a connection of its own, not a
// pooled one: a pooled connection with a notification waiting fails the
// pool's idle probe and is closed.

// Postgres identifier quoting: "name", with embedded quotes doubled.
fn quote_ident(name: str) -> str {
    return "\"" + strings.replace(name, "\"", "\"\"") + "\"";
}

pub fn listen(c: Conn, channel: str, deadline: until) -> result[bool, str] {
    let r = exec(c, "LISTEN " + quote_ident(channel), deadline);
    guard let n = r else let e = err_of(r) {
        return err(e);
    }
    return ok(true);
}

// "*" stops listening on every channel.
pub fn unlisten(c: Conn, channel: str, deadline: until) -> result[bool, str] {
    let target = "*";
    if channel != "*" {
        target = quote_ident(channel);
    }
    let r = exec(c, "UNLISTEN " + target, deadline);
    guard let n = r else let e = err_of(r) {
        return err(e);
    }
    return ok(true);
}

pub fn notify(c: Conn, channel: str, payload: str, deadline: until)
              -> result[bool, str] {
    let r = query(c, "SELECT pg_notify($1, $2)",
                  [arg_text(channel), arg_text(payload)], deadline);
    guard let rows = r else let e = err_of(r) {
        return err(e);
    }
    return ok(true);
}

// The oldest queued notification, or waits for one until the deadline:
// none then. Unlike every other call, reaching the deadline here is not
// an error and does not break the connection -- waiting is the point.
pub fn wait_notification(c: Conn, deadline: until)
                         -> result[opt[Notification], str] {
    let nothing: opt[Notification] = none;
    mutex_lock(c.lock);
    let ur = check_usable(c, until_of(0));
    guard let u = ur else let e = err_of(ur) {
        mutex_unlock(c.lock);
        return err(e);
    }
    while true {
        if len(c.notes) > 0 {
            let first = c.notes[0];
            c.notes = c.notes[1..];
            mutex_unlock(c.lock);
            return ok(some(first));
        }
        let ne = next_msg(c, deadline);
        if ne == "timeout" {
            mutex_unlock(c.lock);
            return ok(nothing);
        }
        if ne != "" {
            break_conn(c, ne);
            mutex_unlock(c.lock);
            return err(ne);
        }
        let t = c.mtyp;
        if t == 65 {
            parse_notification(c);
        } else if t == 83 {
            let cur = cur_of(msg_body(c));
            let k = get_cstr(cur);
            let v = get_cstr(cur);
            c.params[k] = v;
        } else if t == 69 {
            // unprompted, so fatal: the server is ending the session
            let e = format_error(msg_body(c));
            break_conn(c, e);
            mutex_unlock(c.lock);
            return err(e);
        } else if t != 78 {
            let e = "protocol error: unexpected message " + to_str(t) +
                    " while idle";
            break_conn(c, e);
            mutex_unlock(c.lock);
            return err(e);
        }
    }
    mutex_unlock(c.lock);
    return ok(nothing);
}

// ---- reading results -------------------------------------------------

// Postgres type OIDs this driver knows how to read, keyed to the wire
// values pg_type assigns them (see pg_type.dat upstream). Variant names
// are PascalCase, as every slang enum's are; type_name() below lowercases
// on the way out so panic messages still read the actual Postgres type
// name ("int8", not "Int8").
enum PgType {
    Bool = 16,
    Bytea = 17,
    Int8 = 20,
    Int2 = 21,
    Int4 = 23,
    Text = 25,
    Oid = 26,
    Json = 114,
    Float4 = 700,
    Float8 = 701,
    Char = 1042,
    Varchar = 1043,
    Date = 1082,
    Timestamp = 1114,
    Timestamptz = 1184,
    Numeric = 1700,
    Uuid = 2950,
    Jsonb = 3802,
}

fn type_name(oid: int) -> str {
    let r = PgType.from_int(oid);
    guard let t = r else { return "type " + to_str(oid); }
    return strings.to_lower(to_str(t));
}

// The index of the column called `name`. Panics if there is none: the
// query and the code reading it disagree, which is a bug, not a
// condition to handle.
pub fn col(rows: Rows, name: str) -> int {
    let i = 0;
    while i < len(rows.columns) {
        if rows.columns[i] == name {
            return i;
        }
        i = i + 1;
    }
    panic("no column named '" + name + "' (columns: " +
          strings.join(rows.columns, ", ") + ")");
}

fn cell_index(rows: Rows, r: int, c: int) -> int {
    let n = len(rows.columns);
    if r < 0 || r >= rows.count {
        panic("row " + to_str(r) + " out of range (" + to_str(rows.count) +
              " rows)");
    }
    if c < 0 || c >= n {
        panic("column " + to_str(c) + " out of range (" + to_str(n) +
              " columns)");
    }
    return r * n + c;
}

pub fn is_null(rows: Rows, r: int, c: int) -> bool {
    return rows.lens[cell_index(rows, r, c)] == -1;
}

// The cell, which must not be NULL. The getters panic on NULL rather
// than inventing a 0 or "": a NULL the code did not expect is a bug to
// see, and a nullable column is checked with is_null first.
fn cell(rows: Rows, r: int, c: int, want: str) -> bytes {
    let ci = cell_index(rows, r, c);
    let n = rows.lens[ci];
    if n == -1 {
        panic("column '" + rows.columns[c] + "' is NULL in row " + to_str(r) +
              "; check pg.is_null before pg.get_" + want);
    }
    let loc = rows.locs[ci];
    let off = loc & 4294967295;
    return rows.chunks[loc >> 32][off..off + n];
}

// A text value needs one owned str, but does not need a temporary bytes
// slice first. Keep the same row/column/NULL checks as cell().
fn cell_text(rows: Rows, r: int, c: int) -> str {
    let ci = cell_index(rows, r, c);
    let n = rows.lens[ci];
    if n == -1 {
        panic("column '" + rows.columns[c] + "' is NULL in row " + to_str(r) +
              "; check pg.is_null before pg.get_text");
    }
    let loc = rows.locs[ci];
    let off = loc & 4294967295;
    let chunk_index = loc >> 32;
    let chunk = rows.chunks[chunk_index];
    if off < 0 || off > len(chunk) || n < 0 || n > len(chunk) - off {
        panic("column '" + rows.columns[c] + "': invalid text cell bounds");
    }
    return strings.from_bytes(chunk, off, off + n);
}

fn wrong_type(rows: Rows, c: int, want: str) {
    panic("column '" + rows.columns[c] + "' is " + type_name(rows.types[c]) +
          ", which pg.get_" + want + " does not read");
}

// Any column, in Postgres's text form: numbers, dates, uuid and json
// all arrive this way.
pub fn get_text(rows: Rows, r: int, c: int) -> str {
    cell_index(rows, r, c);
    let oid = rows.types[c];
    if !rows.binary_results || !binary_ok(oid) {
        return cell_text(rows, r, c);
    }
    if oid == 16 {
        if bin_bool(rows, r, c) {
            return "t";
        }
        return "f";
    }
    if oid == 17 {
        return "\\x" + encoding.hex_encode(cell(rows, r, c, "text"));
    }
    return to_str(bin_int(rows, r, c));
}

// PostgreSQL binary integers are big-endian two's-complement values of
// the width declared by their OID. Refuse malformed widths before reading.
fn bin_int(rows: Rows, r: int, c: int) -> int {
    let oid = rows.types[c];
    let width = 8;
    if oid == 21 {
        width = 2;
    } else if oid == 23 {
        width = 4;
    }
    let ci = cell_index(rows, r, c);
    let n = rows.lens[ci];
    if n == -1 {
        cell(rows, r, c, "int");
    }
    if n != width {
        panic("column '" + rows.columns[c] + "': binary " + type_name(oid) +
              " cell of " + to_str(n) + " bytes");
    }
    let loc = rows.locs[ci];
    let off = loc & 4294967295;
    let chunk = rows.chunks[loc >> 32];
    if off < 0 || off > len(chunk) || n < 0 || n > len(chunk) - off {
        panic("column '" + rows.columns[c] + "': invalid binary cell bounds");
    }
    if width == 2 {
        return rd16(chunk, off);
    }
    if width == 4 {
        return rd32(chunk, off);
    }
    let value = 0;
    let j = 0;
    while j < 8 {
        value = (value << 8) | chunk[off + j];
        j = j + 1;
    }
    return value;
}

fn bin_bool(rows: Rows, r: int, c: int) -> bool {
    let i = cell_index(rows, r, c);
    let n = rows.lens[i];
    if n == -1 {
        cell(rows, r, c, "bool");
    }
    let loc = rows.locs[i];
    let off = loc & 4294967295;
    let chunk = rows.chunks[loc >> 32];
    if off < 0 || off > len(chunk) || n < 0 || n > len(chunk) - off ||
       n != 1 || chunk[off] > 1 {
        panic("column '" + rows.columns[c] + "': malformed binary bool");
    }
    return chunk[off] == 1;
}

// int2, int4, int8 and oid.
// A timestamptz or timestamp cell as RFC 3339 text: Postgres writes
// "2026-10-13 09:30:15.123456+00" (a space, and an hour-only offset when
// the minutes are zero); this is "2026-10-13T09:30:15.123456+00:00". A
// timestamp without a time zone names no instant and is read as UTC, as
// Go's drivers read it. none for infinity, -infinity and BC dates, which
// a timez.Time cannot hold, and for text that is not a Postgres timestamp.
pub fn timestamp_rfc3339(cell: str, has_tz: bool) -> opt[str] {
    let b = to_bytes(cell);
    let n = len(b);
    if n < 19 || (b[10] != 32 && b[10] != 84) || strings.has_suffix(cell, " BC") {
        return none;
    }
    let head = strings.slice(cell, 0, 10) + "T" + strings.slice(cell, 11, 19);
    // the fraction, then the offset
    let i = 19;
    if i < n && b[i] == 46 {
        i = i + 1;
        while i < n && b[i] >= 48 && b[i] <= 57 {
            i = i + 1;
        }
    }
    let frac = strings.slice(cell, 19, i);
    if !has_tz {
        if i != n {
            return none;
        }
        return some(head + frac + "Z");
    }
    if i >= n || (b[i] != 43 && b[i] != 45) {
        return none;
    }
    let off = strings.slice(cell, i, n);
    // +hh, +hh:mm, or (a historical local mean time) +hh:mm:ss
    if len(off) == 3 {
        return some(head + frac + off + ":00");
    }
    if len(off) == 6 {
        return some(head + frac + off);
    }
    return none;
}

// The instant in a timestamptz (or timestamp, read as UTC) cell. err for
// another column type, infinity, a BC date, or a seconds-level offset.
pub fn get_time(rows: Rows, r: int, c: int) -> result[timez.Time, str] {
    let oid = rows.types[c];
    if oid != 1184 && oid != 1114 {
        return err("column " + rows.columns[c] + " is not a timestamp (type " + to_str(oid) + ")");
    }
    let text = get_text(rows, r, c);
    guard let iso = timestamp_rfc3339(text, oid == 1184) else {
        return err("column " + rows.columns[c] + ": '" + text + "' cannot be a timez.Time " +
                   "(infinity, BC and seconds-level offsets are not supported)");
    }
    return timez.parse_rfc3339(iso);
}

// The exact value of a numeric or integer cell (int2, int4, int8,
// numeric), at the scale Postgres reports: numeric(12, 2) gives "19.90",
// not 19.9. err for another column type, NaN or an infinity, or a value
// past decimal's 38 digits.
pub fn get_decimal(rows: Rows, r: int, c: int) -> result[decimal.Decimal, str] {
    let oid = rows.types[c];
    if oid != 1700 && oid != 20 && oid != 21 && oid != 23 {
        return err("column " + rows.columns[c] + " is not numeric (type " + to_str(oid) + ")");
    }
    let text = get_text(rows, r, c);
    let d = decimal.parse(text);
    if let v = d {
        return ok(v);
    }
    return err("column " + rows.columns[c] + ": " + err_of(d));
}

pub fn get_int(rows: Rows, r: int, c: int) -> int {
    cell_index(rows, r, c);
    let oid = rows.types[c];
    // numeric (1700) too, when the value is a whole number: sum() of an
    // integer column is numeric in Postgres, and reading a total should
    // not need a cast in the SQL. A fraction or a value beyond 64 bits
    // still panics, naming the column.
    if oid != 20 && oid != 21 && oid != 23 && oid != 26 && oid != 1700 {
        wrong_type(rows, c, "int");
    }
    if rows.binary_results && binary_ok(oid) {
        return bin_int(rows, r, c);
    }
    let s = to_str(cell(rows, r, c, "int"));
    let ir = to_int(s);
    guard let v = ir else let e = err_of(ir) {
        if oid == 1700 {
            panic("column '" + rows.columns[c] + "' is numeric " + s +
                  ", which is not a 64-bit integer; use get_float or get_text");
        }
        panic("column '" + rows.columns[c] + "': " + e);
    }
    return v;
}

// float4, float8, numeric, and the integer types. A numeric too precise
// for a double is rounded; read it with get_text to keep every digit.
pub fn get_float(rows: Rows, r: int, c: int) -> float {
    cell_index(rows, r, c);
    let oid = rows.types[c];
    if oid != 700 && oid != 701 && oid != 1700 && oid != 20 && oid != 21 &&
       oid != 23 {
        wrong_type(rows, c, "float");
    }
    if rows.binary_results && binary_ok(oid) && oid != 16 && oid != 17 {
        return bin_int(rows, r, c) as float;
    }
    let s = to_str(cell(rows, r, c, "float"));
    if s == "NaN" || s == "Infinity" || s == "-Infinity" {
        panic("column '" + rows.columns[c] + "' is " + s +
              ", which slang floats written as text cannot carry; use get_text");
    }
    let fr = to_float(s);
    guard let v = fr else let e = err_of(fr) {
        panic("column '" + rows.columns[c] + "': " + e);
    }
    return v;
}

pub fn get_bool(rows: Rows, r: int, c: int) -> bool {
    cell_index(rows, r, c);
    if rows.types[c] != 16 {
        wrong_type(rows, c, "bool");
    }
    if rows.binary_results {
        return bin_bool(rows, r, c);
    }
    return to_str(cell(rows, r, c, "bool")) == "t";
}

// bytea, decoded from the server's hex output format.
pub fn get_bytes(rows: Rows, r: int, c: int) -> bytes {
    cell_index(rows, r, c);
    if rows.types[c] != 17 {
        wrong_type(rows, c, "bytes");
    }
    let raw = cell(rows, r, c, "bytes");
    if rows.binary_results {
        return raw;
    }
    if len(raw) < 2 || raw[0] != 92 || raw[1] != 120 {     // "\x"
        panic("column '" + rows.columns[c] + "': bytea is not in hex " +
              "format; set bytea_output = 'hex'");
    }
    let hr = encoding.hex_decode(to_str(raw[2..]));
    guard let b = hr else let e = err_of(hr) {
        panic("column '" + rows.columns[c] + "': " + e);
    }
    return b;
}

// ---- pool ------------------------------------------------------------

gc struct Idle {
    c: Conn,
    since: duration,
}

// A task parked in acquire, in arrival order in Pool.waiters.
gc struct Waiter {
    wake: chan[int],
    deadline: until,
    got: int,
    c: opt[Conn],
}

// A bounded set of connections to one database, shared by any number of
// tasks.
pub gc struct Pool {
    cfg: Config,
    // Connections open at once, idle and in use together. A task that
    // needs one when all are in use waits for a release.
    max_open: int,
    // Nanoseconds a connection may sit idle before it is closed instead
    // of reused. Default 5 minutes.
    idle_timeout: int,
    // Nanoseconds a connection may sit idle and still be handed out
    // without probing it first. Default 1 second; 0 probes every reuse.
    alive_check_after: int,
    idle: [Idle],
    open: int,
    lock: mutex,
    closed: bool,
    // Tasks waiting for a connection, oldest first from waiters[whead].
    // A release hands its connection straight to the oldest, so a
    // waiter is served in order and wakes once, instead of every waiter
    // polling and the luckiest winning: at 512 tasks on 64 connections
    // the poll was a lottery, and the losers' wait was the p99.
    waiters: [Waiter],
    whead: int,
    // Waiters done with, for the next wait to reuse. A wait lasts as
    // long as the queue ahead of it -- long enough for its Waiter and
    // channel to be promoted -- so a fresh pair per wait was old garbage
    // at the release rate: 3.8 MB more RSS at 512 tasks on 64
    // connections. Never more than the most tasks that waited at once.
    spare: [Waiter],
    // A reaper task is running: it times waiters out at their deadlines
    // and exits when none are left.
    reaping: bool,
    // Connections dialled, and acquisitions served by an idle one.
    dials: int,
    reuses: int,
}

// Parses the url; connects nothing until the first acquire.
pub fn new_pool(url: str, max_open: int) -> result[Pool, str] {
    let cr = parse_url(url);
    guard let cfg = cr else let e = err_of(cr) {
        return err(e);
    }
    if max_open < 1 {
        return err("max_open must be at least 1");
    }
    let idle: [Idle] = [];
    let waiters: [Waiter] = [];
    let spare: [Waiter] = [];
    return ok(Pool { cfg: cfg, max_open: max_open, idle_timeout: 300000000000,
                     alive_check_after: 1000000000, idle: idle, open: 0, lock: make_mutex(), closed: false,
                     waiters: waiters, whead: 0, spare: spare, reaping: false,
                     dials: 0, reuses: 0 });
}

// A waiter for this wait: a spare one if any, its channel empty (its one
// send was received before it was put back). Caller holds p.lock.
fn waiter(p: Pool, deadline: until) -> Waiter {
    if len(p.spare) > 0 {
        let w = pop(p.spare);
        w.deadline = deadline;
        w.got = GOT_NONE;
        return w;
    }
    let nothing: opt[Conn] = none;
    return Waiter { wake: make_chan(1), deadline: deadline, got: GOT_NONE,
                    c: nothing };
}

// The oldest waiter, removed from the queue. Caller holds p.lock and has
// checked p.whead < len(p.waiters).
fn pop_waiter(p: Pool) -> Waiter {
    let w = p.waiters[p.whead];
    p.whead = p.whead + 1;
    if p.whead == len(p.waiters) {
        let none_waiting: [Waiter] = [];
        p.waiters = none_waiting;
        p.whead = 0;
    } else if p.whead >= 64 && p.whead * 2 >= len(p.waiters) {
        // Under steady contention the queue may never empty: drop the
        // served prefix once it is half the list, so it stays bounded
        // by the waiters actually waiting.
        p.waiters = p.waiters[p.whead..];
        p.whead = 0;
    }
    return w;
}

// Grants w its outcome and wakes it. Caller holds p.lock; the wake
// channel has room for this one send, so it never parks.
fn grant(w: Waiter, got: int) {
    w.got = got;
    chan_send(w.wake, 1);
}

// A slot was freed (a connection closed, or a dial failed): if a task is
// waiting, the slot is its to dial. Caller holds p.lock.
fn pass_slot(p: Pool) {
    if p.whead < len(p.waiters) && p.open < p.max_open {
        p.open = p.open + 1;
        p.dials = p.dials + 1;
        grant(pop_waiter(p), GOT_DIAL);
    }
}

// Dials the slot the caller has already counted in p.open.
fn dial(p: Pool, deadline: until) -> result[Conn, str] {
    let cr = connect_config(p.cfg, deadline);
    guard let c = cr else let e = err_of(cr) {
        mutex_lock(p.lock);
        p.open = p.open - 1;
        pass_slot(p);
        mutex_unlock(p.lock);
        return err(e);
    }
    return ok(c);
}

// Times waiters out at their deadlines while any are waiting. One task
// per pool, started by the first waiter and gone once the queue empties:
// select has no timeout arm, and a timer task per waiter would leave one
// sleeping until every served waiter's deadline.
fn reap(p: Pool) {
    while true {
        time.sleep(POOL_REAP);
        mutex_lock(p.lock);
        let expired = 0;
        let i = p.whead;
        while i < len(p.waiters) {
            if until_hit(p.waiters[i].deadline) {
                expired = expired + 1;
            }
            i = i + 1;
        }
        if expired > 0 {
            let keep: [Waiter] = [];
            i = p.whead;
            while i < len(p.waiters) {
                let w = p.waiters[i];
                if until_hit(w.deadline) {
                    grant(w, GOT_TIMEOUT);
                } else {
                    push(keep, w);
                }
                i = i + 1;
            }
            p.waiters = keep;
            p.whead = 0;
        }
        if p.whead == len(p.waiters) {
            p.reaping = false;
            mutex_unlock(p.lock);
            return;
        }
        mutex_unlock(p.lock);
    }
}

// Whether an idle connection can be handed out. Probed before reuse once
// it has sat idle p.alive_check_after or longer: the server closes idle
// sessions on timers of its own (idle_session_timeout, a proxy's), and a
// query written onto a closed connection fails in a way that cannot be
// told from the query itself failing. One released moments ago is handed
// out unprobed, as pgx does below its one second: under load nearly every
// acquire is such a connection, and probing it was one syscall a query --
// a fifth of the PG routes' recv calls, about 2.6 us of CPU a request
// next to Go's ~55 (todo.md R3). A server that ends a session inside that
// second fails the one query that gets it. Called without p.lock, on a
// connection the caller has taken off the idle list.
fn reusable_idle(p: Pool, it: Idle) -> bool {
    let idle_for = time.mono() - it.since;
    if idle_for > p.idle_timeout || !usable(it.c) {
        return false;
    }
    if idle_for < p.alive_check_after {
        return true;
    }
    if it.c.t.ssl != nullptr {
        return net.tls_idle_alive(it.c.t.ssl);
    }
    return net.idle_alive(it.c.t.fd);
}

// A connection for the caller's exclusive use, until release(). Prefer
// pool_query / pool_exec, which cannot forget to release; acquire is for
// a transaction, which needs several statements on one connection.
pub fn acquire(p: Pool, deadline: until) -> result[Conn, str] {
    mutex_lock(p.lock);
    if p.closed {
        mutex_unlock(p.lock);
        return err("pool is closed");
    }
    while len(p.idle) > 0 {
        // Taken off the idle list under the lock, probed after it: the
        // probe is a syscall, and every acquire and release queues behind
        // whoever holds p.lock. With it inside, 3 workers on 64 clients
        // found the lock held on about a fifth of acquires and releases,
        // and each of those parked: a 0.9 ms p90 acquire on a pool that
        // never ran out of connections. The popped connection is ours
        // alone, so nothing else can reach it while it is probed.
        let it = pop(p.idle);
        // Counted now and taken back if the probe fails, so the hit path
        // takes the lock once.
        p.reuses = p.reuses + 1;
        mutex_unlock(p.lock);
        if reusable_idle(p, it) {
            it.c.in_pool = false;
            return ok(it.c);
        }
        // Closed outside the lock too: close() sends Terminate and may
        // wait up to a second for a peer that has stopped reading.
        close(it.c);
        mutex_lock(p.lock);
        p.reuses = p.reuses - 1;
        p.open = p.open - 1;
        if p.closed {
            mutex_unlock(p.lock);
            return err("pool is closed");
        }
        // A task may have queued while this one probed (it saw no idle
        // connection and no free slot): the slot just freed is its.
        pass_slot(p);
    }
    if p.open < p.max_open {
        p.open = p.open + 1;
        p.dials = p.dials + 1;
        mutex_unlock(p.lock);
        return dial(p, deadline);
    }
    if until_hit(deadline) {
        mutex_unlock(p.lock);
        return err("timeout");
    }
    let w = waiter(p, deadline);
    push(p.waiters, w);
    if !p.reaping {
        p.reaping = true;
        spawn reap(p);
    }
    mutex_unlock(p.lock);
    // Exactly one grant is sent; its outcome was set under the lock,
    // before the send, so w is settled once this returns.
    chan_recv(w.wake);
    let got = w.got;
    let granted = w.c;
    let nothing: opt[Conn] = none;
    w.c = nothing;
    mutex_lock(p.lock);
    push(p.spare, w);
    mutex_unlock(p.lock);
    if got == GOT_CONN {
        guard let c = granted else {
            return err("pool: granted no connection");
        }
        return ok(c);
    }
    if got == GOT_DIAL {
        return dial(p, deadline);
    }
    if got == GOT_CLOSED {
        return err("pool is closed");
    }
    return err("timeout");
}

// Returns a connection to the pool: to the oldest waiting task if there
// is one, else to the idle list. One that is broken, closed, or still
// inside a transaction is closed instead, and its slot passed on:
// handing an open transaction to the next caller would run its
// statements inside someone else's uncommitted work.
pub fn release(p: Pool, c: Conn) {
    if c.in_pool {
        panic("pg.release: connection released twice");
    }
    let reusable = usable(c) && c.status == 73 && c.mode == 0;
    let now = time.mono();
    mutex_lock(p.lock);
    if p.closed || !reusable {
        p.open = p.open - 1;
        if !p.closed {
            pass_slot(p);
        }
        mutex_unlock(p.lock);
        close(c);
        return;
    }
    if p.whead < len(p.waiters) {
        // Settled under the lock, woken after it: once popped, the waiter
        // is out of reach of the reaper and pool_close, and the wake (a
        // run-queue push, perhaps a worker's futex) is the slowest step
        // of a release that every other acquire and release would queue
        // behind.
        let w = pop_waiter(p);
        w.c = some(c);
        w.got = GOT_CONN;
        p.reuses = p.reuses + 1;
        mutex_unlock(p.lock);
        chan_send(w.wake, 1);
        return;
    }
    c.in_pool = true;
    push(p.idle, Idle { c: c, since: now });
    mutex_unlock(p.lock);
}

pub fn pool_query(p: Pool, sql: str, args: [Arg], deadline: until)
                  -> result[Rows, str] {
    let ar = acquire(p, deadline);
    guard let c = ar else let e = err_of(ar) {
        return err(e);
    }
    let r = query(c, sql, args, deadline);
    release(p, c);
    return r;
}

pub fn pool_exec(p: Pool, sql: str, deadline: until) -> result[int, str] {
    let ar = acquire(p, deadline);
    guard let c = ar else let e = err_of(ar) {
        return err(e);
    }
    let r = exec(c, sql, deadline);
    release(p, c);
    return r;
}

// Closes every idle connection and fails every waiting acquire.
// Connections in use are closed as they are released; acquire fails from
// now on.
pub fn pool_close(p: Pool) {
    mutex_lock(p.lock);
    p.closed = true;
    for it in p.idle {
        p.open = p.open - 1;
        close(it.c);
    }
    let none_idle: [Idle] = [];
    p.idle = none_idle;
    while p.whead < len(p.waiters) {
        grant(pop_waiter(p), GOT_CLOSED);
    }
    mutex_unlock(p.lock);
}
