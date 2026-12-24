// Same algorithm with scoped threads, at most one extra thread per CPU, as Aster's task.join does.
use std::sync::atomic::{AtomicUsize, Ordering};
use std::thread;

static THREADS: AtomicUsize = AtomicUsize::new(0);

fn insertion(s: &mut [i64]) {
    for i in 1..s.len() {
        let v = s[i];
        let mut j = i;
        while j > 0 && s[j - 1] > v {
            s[j] = s[j - 1];
            j -= 1;
        }
        s[j] = v;
    }
}

fn partition(s: &mut [i64]) -> usize {
    let n = s.len();
    let pivot = s[n - 1];
    let mut k = 0;
    for i in 0..n - 1 {
        if s[i] < pivot {
            s.swap(i, k);
            k += 1;
        }
    }
    s[n - 1] = s[k];
    s[k] = pivot;
    k
}

fn psort(s: &mut [i64], cpus: usize) {
    if s.len() <= 32 {
        insertion(s);
        return;
    }
    let mid = partition(s);
    let (lo, rest) = s.split_at_mut(mid);
    let hi = &mut rest[1..];
    if lo.len() + hi.len() > 4096 && THREADS.fetch_add(1, Ordering::SeqCst) < cpus {
        thread::scope(|sc| {
            sc.spawn(|| psort(hi, cpus));
            psort(lo, cpus);
        });
        THREADS.fetch_sub(1, Ordering::SeqCst);
    } else {
        if lo.len() + hi.len() > 4096 {
            THREADS.fetch_sub(1, Ordering::SeqCst);
        }
        psort(lo, cpus);
        psort(hi, cpus);
    }
}

fn main() {
    let cpus = thread::available_parallelism().map(|n| n.get()).unwrap_or(1);
    let n = 5_000_000;
    let mut v: Vec<i64> = Vec::with_capacity(n);
    let mut x: i64 = 12345;
    for _ in 0..n {
        x = (x * 1103515245 + 12345) % 2147483648;
        v.push(x);
    }
    psort(&mut v, cpus);
    let mut check: i64 = 0;
    for i in 0..n {
        if i > 0 && v[i - 1] > v[i] {
            println!("unsorted");
            return;
        }
        check = (check * 31 + v[i]) % 1000000007;
    }
    println!("{}", check);
}
