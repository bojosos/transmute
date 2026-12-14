use std::{env, fs, path::PathBuf};

fn main() {
    println!("cargo:rerun-if-changed=base.txt");
    let input = fs::read_to_string("base.txt").unwrap();
    let base: u32 = input.trim().parse().unwrap();
    let out = PathBuf::from(env::var_os("OUT_DIR").unwrap());
    fs::write(out.join("base.rs"), format!("{base}u32\n")).unwrap();
}
