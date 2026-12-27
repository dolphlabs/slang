pub let PORT: i32 = 8080;
pub let MASK: u8 = 255;
pub let LOW: i64 = -5;
pub let RATE: float = 2;
pub let HALF: f32 = 0.5;
pub let NAME: str = "limits";
pub let RAW: bytes = b"ab";
pub let ON: bool = true;
pub let PLAIN = 7;
let hidden: i32 = 3;

pub fn times_hidden(x: i32) -> i32 { return x * hidden; }
pub fn over(x: float) -> float { return x / RATE; }
