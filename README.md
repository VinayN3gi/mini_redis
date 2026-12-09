# MiniRedis

MiniRedis is a small Redis-compatible database being built from scratch in C++20. It currently provides a bounded concurrent Winsock server, RESP2 parsing/encoding, an in-memory string key-value database, key expiration, and a disk-based write-ahead log (WAL).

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

The application loads `config/server.conf`, recovers the WAL before listening on `127.0.0.1:6379` by default, and shuts down cleanly on Ctrl+C.

## Tests

```powershell
ctest --test-dir build -C Debug --output-on-failure
```

## Current implementation status

Implemented: project/build foundation, configuration-file loading, console logging, a bounded worker-thread TCP server, RESP2 parsing/encoding, in-memory string storage, SET/GET/DEL/EXISTS/TYPE/DBSIZE/FLUSHDB/PING, EXPIRE/PEXPIRE/TTL/PTTL/PERSIST, SET EX/PX, automatic expiration cleanup, a checksummed WAL with startup recovery, graceful Ctrl+C shutdown, and GoogleTest unit/integration tests.

Not implemented: WAL compaction/snapshots, Redis databases beyond the single logical database, and broader Redis options/commands. The WAL preserves data across restarts; TTL deadlines are persisted as Unix milliseconds and converted back to monotonic deadlines during recovery. RESP messages are limited to 64 MiB, arrays to 100,000 elements, and nesting to 64 levels. The server binds to `127.0.0.1`.

The background expiration scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` and defaults to 100 ms.

## Write-ahead log and durability

WAL persistence is enabled by default. `wal_path` defaults to `data/appendonly.aof` (relative to the process working directory), and its parent directory is created if needed. The WAL is append-only and currently has no compaction, so it grows until manually archived or deleted while MiniRedis is stopped.

Each record contains a magic marker, total length, format version, operation, flags, operation payload, and CRC32 checksum. SET records include the key, value, and optional absolute expiration timestamp in Unix milliseconds. DEL and FLUSHDB records replay in order. Startup validates and replays one bounded record at a time before opening the TCP listener.

The default `wal_sync_policy=always` calls Windows `FlushFileBuffers` before a write is applied to memory and acknowledged. `everysec` acknowledges after the record is written to the operating system and flushes periodically; a crash may therefore lose recent writes, approximately up to the syncing interval. Both policies perform a final sync during orderly shutdown.

An incomplete final record or a complete invalid record at physical EOF is reported and truncated to the last valid record. Invalid records before later data, unsupported format versions, invalid framing, and oversized records fail startup rather than skipping data. When an append or durability operation fails, the write is rejected with a RESP error and is not applied in memory.

Configure persistence in `config/server.conf`:

```ini
wal_enabled=true
wal_path=data/appendonly.aof
wal_sync_policy=always
wal_max_record_size=67108864
```

Set `wal_enabled=false` to run without persistence. `wal_max_record_size` is bounded between 16 bytes and 64 MiB.

Connection handling defaults to 4 worker threads, 100 active clients, and 100 queued connections. These limits are configurable with `worker_threads`, `max_clients`, and `max_pending_connections` in `config/server.conf`. When the pending queue is full or the active-client limit is reached, newly accepted sockets are closed. On shutdown the server stops accepting, signals active handlers, drains queued tasks (which close their sockets without processing commands), and joins all workers. Idle clients are disconnected after five minutes without receiving data; socket send/receive operations have a five-second timeout.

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

## Local concurrency benchmark

With MiniRedis running, build and run the benchmark utility to compare a sequential-client and concurrent-client workload against the same server:

```powershell
cmake --build build --config Release --target miniredis_benchmark
.\build\Release\miniredis_benchmark.exe 6379 8 1000
```

The arguments are port, number of clients, and commands per client. Both modes issue PING on persistent TCP connections and report completed commands, average request/response latency, throughput, and errors. The concurrent mode opens the configured client count simultaneously; the sequential mode uses one connection at a time. Results are local measurements, not general performance claims.
