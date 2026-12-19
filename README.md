# `@aster/task`

Work-stealing M:N stackful tasks and fork-join for [Aster](https://github.com/dspaccapeli/aster). Registers with Aster's runtime Parker hook when imported so `std/sync` channels, `Mutex`, `select`, `std/time.sleep`, and `@aster/net` park tasks instead of blocking worker threads.

## Usage

Add `@aster/task` to your `aster.pkg` (companion `task.c` requires `allow_unsafe`):

```toml
name = "my-app"
allow_unsafe = ["@aster/task"]

[deps]
"@aster/task" = { git = "https://github.com/dspaccapeli/aster-task.git", tag = "v0.0.1" }
```

Fetch and lock:

```sh
aster fetch
```

Then import it in Aster:

```rust
import "@aster/task"
import "std/io"

fn main() -> i32 {
    let t = task.spawn(|| 42)
    io.println(t.join())
    return 0
}
```

## Testing

```sh
aster test
aster test --sanitizer=address
aster test --sanitizer=thread
```

## License

Dual-licensed under Apache-2.0 ([LICENSE-APACHE](LICENSE-APACHE)) or MIT ([LICENSE-MIT](LICENSE-MIT)).
