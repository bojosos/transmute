fn main() {
    let arg = std::env::args().nth(1).unwrap();
    println!(
        "{}@{}: {} {}",
        env!("CARGO_PKG_NAME"),
        env!("CARGO_PKG_VERSION"),
        arg,
        alchemy_local::answer()
    );
}
