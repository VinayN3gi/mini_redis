# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` loads configuration, prints the application identity and listening address, initializes logging, and runs the server until shutdown is requested.
- `include/server/config.h` contains the default server settings; `src/server/config.cpp` loads and validates the key/value settings in `config/server.conf`.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `include/server/tcp_server.h` and `src/server/tcp_server.cpp` own Winsock initialization, the listening socket, active-client limit, and accept loop. The accept thread polls for shutdown, then stops accepting before shutting down client work.
- `include/server/thread_pool.h` and `src/server/thread_pool.cpp` provide a fixed-size worker pool with a bounded pending-task queue. Submission fails when stopping or full. Shutdown rejects new work, drains queued tasks, notifies workers, and joins them.
- `main` loads WAL and snapshot settings, restores the snapshot and recovers the WAL before starting the TCP server, and waits for the acceptor/client pool to stop before shutting down the snapshot scheduler, expiration worker, and WAL.
- `include/protocol/resp_types.h` represents RESP2 simple strings, errors, integers, bulk strings, arrays, and null arrays.
- `include/protocol/resp_parser.h` and `src/protocol/resp_parser.cpp` parse one RESP value incrementally, distinguishing incomplete input from malformed input and enforcing message, string, array, line, and nesting limits.
- `include/protocol/resp_encoder.h` and `src/protocol/resp_encoder.cpp` encode RESP2 values independently of Winsock.
- `include/storage/memtable.h` and `src/storage/memtable.cpp` implement a sorted, sequence-aware active memtable. `include/storage/immutable_memtable.h` and `src/storage/immutable_memtable.cpp` represent frozen read-only batches.
- `include/storage/sstable.h`, `include/storage/sstable_reader.h`, and their source files write and validate sorted SSTables. `include/storage/storage_engine.h` and `src/storage/storage_engine.cpp` coordinate reads across active/immutable memtables and manifest-listed SSTables, plus asynchronous immutable-table flushing.
- `Database` protects the storage engine and expiration metadata with one mutex. For mutations, it holds this mutex while appending the sequenced WAL record and only changes the storage engine after the append meets the configured durability policy. Mutation lock order is database mutex, then WAL mutex, then storage-engine mutex; the WAL sync worker and SSTable flush worker do not acquire the database mutex. Snapshot creation acquires a separate snapshot-operation mutex, copies visible values, absolute TTL metadata, and the last sequence while holding the database mutex, then releases it before writing the file. WAL pruning is disabled in this phase so recovery retains all WAL history. The expiration worker uses the database mutex while scanning expiration metadata; database operations also lazily remove expired keys before reporting them. Its condition variable wakes the worker for orderly shutdown, and destruction joins the worker before releasing database state. Its scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` (100 ms by default).
- `include/storage/wal.h` and `src/storage/wal.cpp` implement a versioned append-only WAL using Windows file APIs. Each bounded record is encoded little-endian as a four-byte `MRWL` magic marker, total record length, format version, operation, flags, sequence number, payload, and CRC32 over the record excluding the checksum. SET payloads contain key/value lengths, an optional Unix expiration timestamp in milliseconds, and the key/value bytes. DEL contains a key; FLUSHDB has no payload. Version 1 WAL files remain readable; version 2 adds sequence numbers.
- `include/storage/snapshot.h` and `src/storage/snapshot.cpp` implement full-state snapshots using bounded length-prefixed records and CRC32 checksums. The header records the creation time, record count, and last included mutation sequence. Records contain binary-safe key/value bytes and an optional Unix-millisecond expiration timestamp.
- Database mutations produce SET records for value writes and TTL changes, DEL records for deletion and immediate expiration, and FLUSHDB records for clearing. Read-only operations do not write the WAL. Expiration cleanup itself does not append records: persisted absolute expiration timestamps ensure elapsed keys are omitted at recovery.
- The snapshot is validated in full before any records are applied. Recovery tries the primary snapshot, then `.bak`; invalid files remain available for diagnosis. If neither snapshot is valid, recovery proceeds from the WAL only if its sequence range can prove the complete state.
- The WAL is recovered sequentially, one record at a time, before the expiration worker and TCP listener start. Recovery validates length, version, operation, payload, sequence continuity, and checksum and reports replay/skip counts. It applies only records newer than the snapshot sequence. Incomplete trailing records and invalid complete records at physical EOF are truncated to the last valid record. Corrupt records followed by additional log bytes, unsupported format versions, sequence gaps, invalid framing, and oversized records fail startup; recovery never skips middle corruption.
- `wal_sync_policy=always` calls `FlushFileBuffers` before applying a mutation in memory and replying. `everysec` writes records immediately and flushes in a periodic worker, which may lose recent writes on a crash (approximately one sync interval); orderly shutdown flushes and closes the file. WAL append/sync failures reject writes with a `MISCONF` RESP error and leave their in-memory state unchanged.
- TTL deadlines are stored in memory using `steady_clock` and encoded in the WAL using Unix epoch milliseconds. Recovery discards already-expired SET records and reconstructs remaining deadlines from the wall-clock timestamp. `PERSIST` and plain SET append a new SET record without an expiration, removing older TTL metadata during replay.
- The snapshot binary format is little-endian: a 36-byte header contains `MRDS`, format version, header length, creation Unix milliseconds, last sequence, record count, and header CRC32. Each record contains total length, key/value lengths, an expiration flag and optional Unix-millisecond deadline, key/value bytes, and a record CRC32. Record lengths are bounded by `wal_max_record_size`.
- A snapshot is written to `.tmp`, synchronized with `FlushFileBuffers`, fully revalidated, and committed using `ReplaceFileW` with the previous primary retained as `.bak`; when no primary exists, `MoveFileExW` installs it with write-through semantics. `SAVE` waits synchronously for this commit. Periodic snapshots use one joined worker; shutdown stops it, performs the optional final snapshot, then syncs and closes the WAL.
- `snapshot_enabled` controls periodic snapshot creation; startup still loads the configured snapshot and `SAVE` remains available when periodic snapshots are disabled. If snapshot files are invalid and the WAL contains no complete history, startup fails instead of treating the database as empty.
- The WAL is not pruned or rotated in this phase. Keeping the full log avoids deleting history before SSTable/manifest recovery has been exercised across all crash points. Writes made while snapshot I/O is in progress have sequence numbers greater than the captured snapshot sequence and remain replayable.
- `include/database/command_executor.h` and `src/database/command_executor.cpp` validate and execute the supported commands without any socket dependencies, including EXPIRE, PEXPIRE, TTL, PTTL, PERSIST, and SET EX/PX.
- `include/server/client_handler.h` and `src/server/client_handler.cpp` own each client socket, buffer fragmented input, execute every complete pipelined command array against the shared database, and send RESP-encoded replies. The acceptor transfers socket ownership to the handler task; rejected connections are closed immediately. A five-minute idle timeout and bounded pending queue prevent unbounded connection retention.
- Database operations and the expiration worker use the database mutex to coordinate storage operations and expiry metadata. Client workers share the database and command executor behavior, while each handler owns its parser, buffers, encoder, and command executor instance.
- `tests/` contains GoogleTest unit/integration coverage and `tests/benchmark/client_benchmark.cpp`, a local sequential-versus-concurrent PING benchmark utility.

Snapshots retain only the current file and one backup; they are not compressed and `BGSAVE` is not implemented. Without WAL enabled, mutations since the most recent committed snapshot can be lost on a crash. There is no replication, multi-process file locking, or WAL segment rotation. The `wal_path` and `snapshot_path` settings are relative to the process working directory.

## LSM-tree and recovery

The storage path is:

```text
Client
  ↓
Command Executor
  ↓
Storage Engine
  ├── Active Memtable
  ├── Immutable Memtables
  └── SSTables selected by MANIFEST
  ↓
WAL
```

Mutations receive increasing sequence numbers under the database mutex. The WAL record is appended and meets the configured durability policy before the same sequence is applied to the active memtable. Once the approximate active-memtable memory usage reaches `memtable_max_size_mb`, the table is frozen and queued for background flush. The queue is bounded by `max_immutable_memtables`; when full, writers wait until a flush finishes. A flush writes and syncs a uniquely named SSTable, validates it with the reader, and atomically commits a new checksummed manifest before the table is treated as durable metadata. A failure retains the immutable records and reports an error; WAL contents are retained for recovery.

The version-1 SSTable format is little-endian. Its 48-byte `MRST` header stores format version, table identifier, minimum and maximum record sequence, record count, checksum setting, and header CRC32. Records are strictly sorted by key and contain a 29-byte fixed header (record length, key/value lengths, sequence, absolute Unix-millisecond expiration, and tombstone/baseline flags), binary-safe key/value bytes, and a CRC32. Lengths are validated against the configured record limit before memory allocation. The version-2 `MRMF` manifest stores covered and clear sequence numbers, explicit SSTable descriptors, and each table's level, protected by CRC32. Version-1 manifests are accepted and their tables are treated as Level 0. Recovery never loads arbitrary `.sst` files; it opens only manifest-listed tables and verifies their headers, checksums, ordering, sequence ranges, and non-overlapping higher-level key ranges.

Reads examine active data, the in-flight and queued immutable memtables, and SSTables. The highest applicable sequence wins, independent of physical search order. Tombstones hide older values, expired values are not returned, and a `FLUSHDB` clear-sequence barrier hides all older records in every layer. Snapshot data is restored as a baseline at its snapshot sequence; older SSTable records cannot resurrect keys omitted from that full-state snapshot. WAL replay starts after the maximum of the snapshot sequence and manifest-covered sequence, and finishes before the server accepts clients.

The configuration keys for storage are `memtable_max_size_mb`, `max_immutable_memtables`, `sstable_directory`, `sstable_block_size_kb`, and `sstable_checksum_enabled`. The current reader maintains an in-memory key-to-file-offset index; block-based indexing is not implemented, so the block-size setting is reserved.

## Leveled compaction

The compaction flow is:

```text
Active/Immutable Memtables
          ↓
       SSTables
          ↓
 Compaction Scheduler
          ↓
  SSTable Selection
          ↓
   Merge and Cleanup
          ↓
  New SSTable Files
          ↓
 Atomic Manifest Update
          ↓
  Old SSTable Cleanup
```

Level 0 accepts overlapping flush outputs. Once `level0_file_threshold` is met, the strategy chooses a bounded group of Level 0 files and every overlapping Level 1 file. It publishes the merged key range as Level 1, which remains non-overlapping. If Level 1's total bytes exceed `level1_max_size_mb`, Level 1 files are merged with all overlapping Level 2 files. Compaction input count is bounded by `max_compaction_input_files`; if a safe range merge needs more inputs than that limit, the strategy defers it. The scheduler is one joined worker, wakes after flushes and at `compaction_interval_seconds`, and serializes jobs so input files cannot be selected by overlapping jobs. Reads and writes continue during merge; selected readers remain active until the new manifest commits.

For each key, compaction resolves the highest sequence among selected files and writes at most that selected winner. There are no historical read snapshots in the current database API, so older versions inside the selected set are obsolete. A tombstone is dropped only when no older version can remain in an unselected SSTable, any active/immutable/in-flight memtable, or the latest committed snapshot baseline. The scheduler pauses compaction while snapshot I/O is in progress and records snapshot keys after commit; this prevents a later restart from restoring an older value from a snapshot whose WAL tail is already covered by the manifest. An expired value follows the same rule: it is dropped when no older value can reappear; otherwise its expiry timestamp is preserved as the winner to keep older data hidden. Live expiration metadata is always copied as the original absolute Unix-millisecond deadline.

Compaction synchronizes and validates each uniquely named output SSTable before updating the manifest. The primary manifest is atomically replaced using Windows `ReplaceFileW`; a synchronized backup copy is refreshed only after the primary commit. Input files are not deleted until both manifest references are safe to remove. A crash before commit leaves the old manifest and inputs authoritative; unreferenced output files are cleaned during startup. A crash after commit leaves the new manifest authoritative; files still referenced by a valid backup are kept until a later safe cleanup. Failure before commit leaves the input set untouched and records the error in storage statistics.

`Database::StorageStatistics()` exposes total active table count, per-level counts, on-disk SSTable usage, completed/failed jobs, records processed/discarded, tombstones retained/removed, and bytes reclaimed. These counters are process-local and reset at restart; the project does not add an `INFO STORAGE` command.

Compaction settings are `compaction_enabled`, `compaction_strategy` (currently only `leveled`), `level0_file_threshold`, `level1_max_size_mb`, `max_compaction_input_files`, `compaction_interval_seconds`, and `tombstone_cleanup_enabled`. Compaction materializes selected input records in memory, supports only Levels 0–2, and has no block cache or bloom filters. Level 2 can grow without a further level, and input ranges that cannot fit under the configured input cap remain uncompacted. The WAL remains unpruned for recovery safety.

For persistent mutations, the request path is:

```text
Client Command → Command Executor → Database/WAL Coordination
              → WAL Append → Durability Confirmation → Client Response
```

Startup recovery order is:

```text
Snapshot → Restore Database → Replay Newer WAL Records → Start TCP Server
```
