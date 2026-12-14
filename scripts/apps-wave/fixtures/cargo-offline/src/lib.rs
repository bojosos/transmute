const BASE: u32 = include!(concat!(env!("OUT_DIR"), "/base.rs"));

pub fn answer() -> u32 {
    BASE + env!("SDK_CARGO_OFFSET").parse::<u32>().unwrap()
}
