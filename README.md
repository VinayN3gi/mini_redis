# MiniRedis

MiniRedis is a small Redis-compatible database being built from scratch in C++20. It currently provides a sequential Winsock server, RESP2 parsing/encoding, an in-memory string key-value database, and key expiration.

## Technology stack

- C++20
- CMake
- MSVC on Windows 10/11
- GoogleTest for unit tests
- Winsock2 for TCP networking

GoogleTest is fetched by CMake during configuration, so the first configure requires an internet connection.

## Windows prerequisites

- Windows 10 or 11
- Visual Studio 2022 with the **Desktop development with C++** workload
- CMake 3.21 or newer
- Git
- An internet connection for the initial GoogleTest download

## Build

Run these commands from the project root in Developer PowerShell for Visual Studio:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Debug
```

For an optimized build, replace `Debug` with `Release`.

## Run

```powershell
.\build\Debug\miniredis.exe
```

The application loads `config/server.conf`, listens on `127.0.0.1:6379` by default, and shuts down cleanly on Ctrl+C.

## Tests

```powershell
ctest --test-dir build -C Debug --output-on-failure
```

## Current implementation status

Implemented: project/build foundation, configuration-file loading, console logging, a sequential localhost TCP server, RESP2 parsing/encoding, in-memory string storage, SET/GET/DEL/EXISTS/TYPE/DBSIZE/FLUSHDB/PING, EXPIRE/PEXPIRE/TTL/PTTL/PERSIST, SET EX/PX, automatic expiration cleanup, graceful Ctrl+C shutdown, and GoogleTest unit/integration tests.

Not implemented: disk persistence, concurrent client handling, Redis databases beyond the single in-memory database, and broader Redis options/commands. Expiration uses the process-local monotonic clock and is not preserved across restarts. RESP messages are limited to 64 MiB, arrays to 100,000 elements, and nesting to 64 levels. The server binds to `127.0.0.1`; clients are handled sequentially.

The background expiration scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` and defaults to 100 ms.

The server reads `config/server.conf` relative to the working directory. Start it from the project root:

```powershell
.\build\Debug\miniredis.exe
```

Use `redis-cli` through WSL2 with localhost forwarding enabled, or another client environment that can reach the Windows localhost listener:

```powershell
wsl redis-cli -h 127.0.0.1 -p 6379 PING
wsl redis-cli -h 127.0.0.1 -p 6379 SET name Vinay
wsl redis-cli -h 127.0.0.1 -p 6379 GET name
wsl redis-cli -h 127.0.0.1 -p 6379 SET age 22
wsl redis-cli -h 127.0.0.1 -p 6379 GET age
wsl redis-cli -h 127.0.0.1 -p 6379 EXISTS name
wsl redis-cli -h 127.0.0.1 -p 6379 DEL age
wsl redis-cli -h 127.0.0.1 -p 6379 EXISTS age
wsl redis-cli -h 127.0.0.1 -p 6379 DBSIZE
wsl redis-cli -h 127.0.0.1 -p 6379 TYPE name
wsl redis-cli -h 127.0.0.1 -p 6379 FLUSHDB
wsl redis-cli -h 127.0.0.1 -p 6379 DBSIZE
wsl redis-cli -h 127.0.0.1 -p 6379 SET session Vinay EX 2
wsl redis-cli -h 127.0.0.1 -p 6379 TTL session
wsl redis-cli -h 127.0.0.1 -p 6379 PTTL session
wsl redis-cli -h 127.0.0.1 -p 6379 PERSIST session
wsl redis-cli --no-raw -h 127.0.0.1 -p 6379 GET nonexistent
```

Use `EXPIRE key seconds`, `PEXPIRE key milliseconds`, `TTL key`, `PTTL key`, and `PERSIST key` to manage expiration. Expected results include `PONG`, `OK`, `Vinay`, integer counts, `string`, TTL values of `-1` for persistent keys and `-2` for missing/expired keys, and `(nil)` for a missing GET. A PowerShell-only protocol check can send a RESP2 `PING` array:

```powershell
$client = [System.Net.Sockets.TcpClient]::new("127.0.0.1", 6379)
$stream = $client.GetStream()
$reader = [System.IO.StreamReader]::new($stream)
$request = [System.Text.Encoding]::ASCII.GetBytes("*1`r`n`$4`r`nPING`r`n")
$stream.Write($request, 0, $request.Length)
$reader.ReadLine()
$client.Close()
```

Only the documented commands are supported; unsupported Redis features are not implied by `redis-cli` connectivity.
