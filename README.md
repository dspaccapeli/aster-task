<p align="center">
  <img src="docs/aster-task-mascot.png" alt="@aster/task mascot" width="160" />
</p>

<h1 align="center">@aster/task</h1>

<p align="center">
  <strong>Work-stealing M:N stackful tasks and fork-join for <a href="https://github.com/dspaccapeli/aster">Aster</a> — uncolored concurrency over the same <code>std/sync</code> primitives.</strong>
</p>

---

## Why `@aster/task`?

- **No `async`/`await` coloring.** Tasks run on a work-stealing pool (one worker thread per CPU) with 512 KB stacks and register automatically with Aster's runtime Parker hook when imported.
- **Seamless `std/sync`, `std/time`, and `@aster/net` integration.** Waiting on channels, `Mutex`, `select`, `time.sleep`, or non-blocking sockets parks the task instead of blocking its worker thread.
- **Scoped fork-join (`task.join`).** Borrow disjoint local variables across parallel branches without moving or cloning them—enforced by Aster's call-site aliasing rules.
- **No data races in safe code.** The compiler checks that whatever a task captures or returns may be used from another thread (`Sendable`).
- **Deterministic cleanup.** Dropping a `Task<T>` without calling `.join()` lets it finish on its own and drops its result automatically.

## Install

Add `@aster/task` to your `aster.pkg` (companion `task.c` requires `allow_unsafe`):

```toml
name = "my-app"
allow_unsafe = ["@aster/task"]

[deps]
"@aster/task" = { git = "https://github.com/dspaccapeli/aster-task.git", tag = "v0.0.2" }
```

Fetch and pin its SHA-256 in `aster.lock`:

```sh
aster fetch
```

## A taste

```rust
import "@aster/task"
import "std/core"
import "std/io"
import "std/sync"

fn main() -> i32 {
    let rx = sync.Receiver<i64>.new(32)
    for i in 1..101 {
        let tx = rx.sender()
        let t = task.spawn([sink tx, sink i] || {
            let _ = tx.send(i as i64)
            return 0
        })
        core.drop(t)
    }

    var sum = 0 as i64
    rx.each(inout [sum] |v| { sum += v })
    io.println(sum) // 5050

    // Fork-join borrows disjoint locals directly:
    var left = 0
    var right = 0
    task.join(inout [left] || { left = 20 }, inout [right] || { right = 22 })
    io.println(left + right) // 42
    return 0
}
```

## API

| Item | Description |
| :--- | :--- |
| `spawn<T: Sendable>(sink f: @sendable sink fn() -> T) -> Task<T>` | Starts `f` as a lightweight task; captured `sink` values move to the task. What it captures and returns must be `Sendable` |
| `Task<T>.join(sink self) -> T` | Parks until the task finishes and returns its result |
| `join(f: @sendable inout fn(), g: @sendable inout fn())` | Runs `f` here and `g` on the work-stealing pool; returns when both finish. They may borrow the caller's variables, but not both change the same one |
| `sleep(ms: i64)` | Parks the task for `ms` milliseconds while other tasks run |
| `yield()` | Yields the current worker to other runnable tasks |

## Testing

```sh
aster test
aster test --sanitizer=address
aster test --sanitizer=thread
```

## License

Dual-licensed under either of Apache License, Version 2.0 ([LICENSE-APACHE](LICENSE-APACHE)) or MIT License ([LICENSE-MIT](LICENSE-MIT)), at your option.
