# MiniRedis

MiniRedis is a small Redis-compatible database being built from scratch in C++20. It currently provides a bounded concurrent Winsock server, RESP2 parsing/encoding, an LSM-tree string key-value store, key expiration, a disk-based write-ahead log (WAL), and atomic database snapshots.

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

The application loads `config/server.conf`, restores a snapshot and replays newer WAL records before listening on `127.0.0.1:6379` by default, and shuts down cleanly on Ctrl+C.

## Tests

```powershell
ctest --test-dir build -C Debug --output-on-failure
```

## Current implementation status

Implemented: project/build foundation, configuration-file loading, console logging, a bounded worker-thread TCP server, RESP2 parsing/encoding, an LSM-tree storage engine with active/immutable memtables and SSTables, SET/GET/DEL/EXISTS/TYPE/DBSIZE/FLUSHDB/PING/SAVE, EXPIRE/PEXPIRE/TTL/PTTL/PERSIST, SET EX/PX, automatic expiration cleanup, a checksummed sequenced WAL with startup recovery, atomic snapshots with periodic and shutdown scheduling, graceful Ctrl+C shutdown, and GoogleTest unit/integration tests.

Not implemented: Redis databases beyond the single logical database and broader Redis options/commands. RESP messages are limited to 64 MiB, arrays to 100,000 elements, and nesting to 64 levels. The server binds to `127.0.0.1`.

The background expiration scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` and defaults to 100 ms.

## Write-ahead log and durability

WAL persistence is enabled by default. `wal_path` defaults to `data/appendonly.aof` (relative to the process working directory), and its parent directory is created if needed. WAL records use a checksummed version 2 format with monotonically increasing sequence numbers; existing version 1 logs remain readable. Record sequences let recovery skip operations covered by a snapshot.

Each WAL record contains a magic marker, total length, format version, operation, flags, sequence number, operation payload, and CRC32 checksum. SET records include the key, value, and optional absolute expiration timestamp in Unix milliseconds. DEL and FLUSHDB records replay in order. Startup validates and replays one bounded record at a time before opening the TCP listener.

The default `wal_sync_policy=always` calls Windows `FlushFileBuffers` before a write is applied to memory and acknowledged. `everysec` acknowledges after the record is written to the operating system and flushes periodically; a crash may therefore lose recent writes, approximately up to the syncing interval. Both policies perform a final sync during orderly shutdown.

An incomplete final record or a complete invalid record at physical EOF is reported and truncated to the last valid record. Invalid records before later data, unsupported format versions, invalid framing, and oversized records fail startup rather than skipping data. When an append or durability operation fails, the write is rejected with a RESP error and is not applied in memory.

Configure persistence in `config/server.conf`:

```ini
wal_enabled=true
wal_path=data/appendonly.aof
wal_sync_policy=always
wal_max_record_size=67108864
```

Set `wal_enabled=false` to run without WAL persistence. Snapshots can still be enabled independently, but without a WAL a crash during a snapshot interval can lose mutations since the last committed snapshot. `wal_max_record_size` is bounded between 24 bytes and 64 MiB and also bounds snapshot records.

## Snapshots and recovery

Snapshots are enabled by default at `data/dump.rdb`. They reduce restart work by recording the full live database state, so startup restores the latest valid snapshot and replays only newer WAL records. `SAVE` creates a snapshot synchronously and returns `OK` only after it has been synchronized, validated, and committed.

The binary snapshot format is little-endian. Its 36-byte header contains the `MRDS` marker, format version, header length, creation time in Unix milliseconds, last included WAL sequence, record count, and CRC32. Each length-prefixed record contains key/value lengths, an expiration-present flag, an optional absolute expiration time in Unix milliseconds, the key and value bytes, and a CRC32. Snapshot records preserve binary-safe keys and values. Expired keys are omitted from snapshots and discarded during restore.

Snapshot creation writes `snapshot_path.tmp`, calls Windows `FlushFileBuffers`, validates the finished file, then commits it with Windows `ReplaceFileW` (retaining the previous primary as `snapshot_path.bak`) or `MoveFileExW` when no primary exists. A failed write or validation leaves the current snapshot and WAL unchanged. Invalid primary snapshots are preserved for diagnosis, and recovery tries the backup before relying on the WAL. If neither a valid snapshot nor an unpruned WAL can cover the sequence history, startup fails instead of silently returning incomplete data.

WAL cleanup is intentionally disabled while SSTable recovery is introduced. WAL records remain intact, including mutations newer than the latest snapshot or SSTable manifest. Snapshots and mutations share sequence ordering under the database mutex. Snapshot file I/O happens after releasing that mutex, so concurrent writes have higher sequence numbers and remain available for WAL replay.

Automatic snapshot settings in `config/server.conf`:

```ini
snapshot_enabled=true
snapshot_path=data/dump.rdb
snapshot_interval_seconds=300
snapshot_on_shutdown=true
```

`snapshot_enabled` controls periodic snapshots; the configured snapshot is still loaded during recovery when periodic snapshots are disabled, and manual `SAVE` remains available. The periodic worker is joined during shutdown. Snapshot failures are logged and do not terminate the periodic worker; a failed explicit `SAVE` is returned as a RESP error. `snapshot_on_shutdown` performs a final synchronous snapshot after client work and the periodic worker have stopped, before the WAL is closed (only when `snapshot_enabled=true`).

The recovery flow is:

```text
Snapshot → Restore Database → Replay Newer WAL Records → Start TCP Server
```

## LSM-tree storage

The storage engine buffers sorted, sequence-numbered records in an active memtable. When it reaches `memtable_max_size_mb`, it is frozen as an immutable memtable and a new active memtable accepts writes. A bounded background worker writes immutable tables to unique SSTable files; writers apply backpressure when the immutable queue is full. The WAL is appended and made durable according to `wal_sync_policy` before the database applies and acknowledges each mutation.

Reads examine the active memtable, in-flight and queued immutable memtables, and manifest-listed SSTables. The highest visible sequence wins; tombstones hide older values, and absolute Unix-millisecond expiration timestamps are checked at read and recovery time. `FLUSHDB` advances a persisted clear-sequence barrier so old SSTable contents cannot reappear.

SSTables use a version-1 little-endian `MRST` format: a 48-byte header stores the table id, minimum/maximum sequence, record count, checksum setting, and header CRC32. Sorted records have a 29-byte fixed header (record/key/value lengths, sequence, optional expiration, and flags), key/value bytes, and a CRC32. Lengths are bounded before allocation. The version-2 `MRMF` manifest records sequence coverage, clear sequence, explicit SSTable filenames, metadata, and levels; version-1 manifests are read as Level 0. Recovery validates the manifest and each listed table and ignores unlisted files. Manifest updates use synchronized temporary files and Windows atomic replacement with a synchronized backup.

Startup loads manifest-listed SSTables, restores the latest valid snapshot, and replays WAL records newer than the greatest covered sequence. Snapshot records form a baseline at the snapshot sequence; older SSTable versions are hidden. A background leveled compaction worker merges overlapping files, retains the newest version per key, safely removes obsolete tombstones/expired values, and reclaims files after manifest commit. The WAL is not truncated. The reader currently builds an in-memory key index; `sstable_block_size_kb` is reserved for later block-based indexing. There is no bloom filter, block cache, or WAL segment rotation yet.

Configure the LSM storage in `config/server.conf`:

```ini
memtable_max_size_mb=64
max_immutable_memtables=2
sstable_directory=data/sstables
sstable_block_size_kb=4
sstable_checksum_enabled=true
compaction_enabled=true
compaction_strategy=leveled
level0_file_threshold=4
level1_max_size_mb=256
max_compaction_input_files=8
compaction_interval_seconds=30
tombstone_cleanup_enabled=true
```

Level 0 may contain overlapping SSTables. Compaction selects a bounded group of Level 0 files and every overlapping Level 1 file, then writes a non-overlapping Level 1 range. When Level 1 exceeds `level1_max_size_mb`, it is merged with overlapping Level 2 files. If a safe range merge would exceed `max_compaction_input_files`, that job is deferred. Only the `leveled` strategy is supported.

Compaction merges the selected input records by key and sequence number. It retains the newest selected value, including absolute TTL metadata. Tombstones and expired winners are discarded only when no older version exists in an unselected SSTable, active/immutable memtable, or committed snapshot baseline; otherwise they remain to prevent stale values from reappearing. Compaction pauses while a snapshot is being committed, then protects keys present in that snapshot from later tombstone removal. Live expiration metadata is always copied as the original absolute Unix-millisecond deadline. There are no historical read snapshots, so older versions inside the selected inputs are not retained after their latest version is resolved.

Compaction writes and synchronizes unique SSTables, validates them, and commits a new checksummed manifest before deleting old files. Manifest replacement uses `ReplaceFileW`; the backup is refreshed only after the new primary is committed. Startup preserves files referenced by either valid manifest and removes unreferenced SSTables and temporary files. `Database::StorageStatistics()` exposes table counts by level, on-disk SSTable bytes, compaction job/failure counts, processed/discarded records, tombstone counts, and reclaimed bytes. These counters are runtime statistics and reset on restart; there is no Redis `INFO STORAGE` command.

Compaction processing currently materializes selected inputs in memory, supports only Levels 0–2, and does not use a block cache or bloom filters. A Level 2 range is not promoted further, so Level 2 can grow. If a Level 0/1 range overlaps too many target-level files to fit the configured input cap, it remains uncompacted. Old files are retained until the synchronized backup manifest also references the newly committed table set.

Only one current snapshot and one backup are retained. There is no multi-process file locking, snapshot compression, asynchronous `BGSAVE`, or WAL segment rotation; the snapshot is assembled from an in-memory copy of current entries.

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
