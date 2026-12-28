struct Holder<'a> { r: &'a int }
fn put(c: chan[Holder]) {
    let x = 7;
    chan_send(c, Holder { r: &x });
}

let c: chan[Holder] = make_chan(1);
put(c);
