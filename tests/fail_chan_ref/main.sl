// A channel hands its values to whoever receives, whenever that is.
fn put(c: chan[&int]) {
    let x = 7;
    chan_send(c, &x);
}

let c: chan[&int] = make_chan(1);
put(c);
