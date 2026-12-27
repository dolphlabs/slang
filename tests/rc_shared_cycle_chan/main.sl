// Cycles through a channel's queue: a value waiting in a channel that the
// value itself holds. A channel is shared from the start, and a value sent
// on one is shared too, so these leak with no other task taking part until
// the shared collector exists (shared-cycles-design.md).

gc struct Actor {
    id: int,
    inbox: chan[Actor],
}

// No gc struct at all: the channel holds a copy of the request, which
// holds the channel.
struct Request {
    id: int,
    reply: chan[Request],
}

fn actor(i: int) -> int {
    let a = Actor { id: i, inbox: make_chan(4) };
    chan_send(a.inbox, a);
    chan_send(a.inbox, a);
    return a.id;
}

fn request(i: int) -> int {
    let r = Request { id: i, reply: make_chan(1) };
    chan_send(r.reply, r);
    return r.id;
}

// Two actors in each other's queue, one of them received again.
fn two(i: int) -> int {
    let a = Actor { id: i, inbox: make_chan(4) };
    let b = Actor { id: i, inbox: make_chan(4) };
    chan_send(a.inbox, b);
    chan_send(b.inbox, a);
    chan_send(b.inbox, a);
    let got = chan_recv(b.inbox);
    return b.id;
}

let sum = 0;
for i in 0..500 {
    sum += actor(i) + request(i) + two(i);
}
println(sum);
