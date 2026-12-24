// Rust's std has no tasks: 100k OS threads in batches of 1,000, for comparison with tasks and goroutines.
use std::thread;

fn main() {
    let mut total: i64 = 0;
    for batch in 0..100 {
        let handles: Vec<_> = (0..1000)
            .map(|i| {
                let n = batch * 1000 + i;
                thread::spawn(move || (n % 7) as i32)
            })
            .collect();
        for h in handles {
            total += h.join().unwrap() as i64;
        }
    }
    println!("{}", total);
}
