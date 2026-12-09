# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` loads configuration, prints the application identity and listening address, initializes logging, and runs the server until shutdown is requested.
- `include/server/config.h` contains the default server settings; `src/server/config.cpp` loads and validates the key/value settings in `config/server.conf`.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `include/server/tcp_server.h` and `src/server/tcp_server.cpp` own Winsock initialization, the listening socket, active-client limit, and accept loop. The accept thread polls for shutdown, then stops accepting before shutting down client work.
- `include/server/thread_pool.h` and `src/server/thread_pool.cpp` provide a fixed-size worker pool with a bounded pending-task queue. Submission fails when stopping or full. Shutdown rejects new work, drains queued tasks, notifies workers, and joins them.
- `main` loads WAL settings, recovers storage before starting the TCP server, and waits for the acceptor/client pool to stop before shutting down the expiration and WAL workers.
- `include/protocol/resp_types.h` represents RESP2 simple strings, errors, integers, bulk strings, arrays, and null arrays.
- `include/protocol/resp_parser.h` and `src/protocol/resp_parser.cpp` parse one RESP value incrementally, distinguishing incomplete input from malformed input and enforcing message, string, array, line, and nesting limits.
- `include/protocol/resp_encoder.h` and `src/protocol/resp_encoder.cpp` encode RESP2 values independently of Winsock.
- `include/database/hash_store.h` and `src/database/hash_store.cpp` store string keys and values in an `unordered_map`. `Database` owns separate expiration metadata keyed by the same strings and uses `steady_clock` deadlines.
- `Database` protects the value store and expiration metadata with one mutex. For mutations, it holds this mutex while appending the WAL record and only changes memory after the append meets the configured durability policy. The lock order is database mutex, then WAL mutex; the WAL sync worker never acquires the database mutex. The expiration worker uses the database mutex while scanning only expiration metadata; database operations also lazily remove expired keys before reporting them. Its condition variable wakes the worker for orderly shutdown, and destruction joins the worker before releasing database state. Its scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` (100 ms by default).
- `include/storage/wal.h` and `src/storage/wal.cpp` implement a versioned append-only WAL using Windows file APIs. Each bounded record is encoded little-endian as a four-byte `MRWL` magic marker, total record length, format version, operation, flags, payload, and CRC32 over the record excluding the checksum. SET payloads contain key/value lengths, an optional Unix expiration timestamp in milliseconds, and the key/value bytes. DEL contains a key; FLUSHDB has no payload.
- Database mutations produce SET records for value writes and TTL changes, DEL records for deletion and immediate expiration, and FLUSHDB records for clearing. Read-only operations do not write the WAL. Expiration cleanup itself does not append records: persisted absolute expiration timestamps ensure elapsed keys are omitted at recovery.
- The WAL is recovered sequentially, one record at a time, before the expiration worker and TCP listener start. Recovery validates length, version, operation, payload, and checksum and reports record counts. Incomplete trailing records and invalid complete records at physical EOF are truncated to the last valid record. Corrupt records followed by additional log bytes, unsupported format versions, invalid framing, and oversized records fail startup; recovery never skips middle corruption.
- `wal_sync_policy=always` calls `FlushFileBuffers` before applying a mutation in memory and replying. `everysec` writes records immediately and flushes in a periodic worker, which may lose recent writes on a crash (approximately one sync interval); orderly shutdown flushes and closes the file. WAL append/sync failures reject writes with a `MISCONF` RESP error and leave their in-memory state unchanged.
- TTL deadlines are stored in memory using `steady_clock` and encoded in the WAL using Unix epoch milliseconds. Recovery discards already-expired SET records and reconstructs remaining deadlines from the wall-clock timestamp. `PERSIST` and plain SET append a new SET record without an expiration, removing older TTL metadata during replay.
- `include/database/command_executor.h` and `src/database/command_executor.cpp` validate and execute the supported commands without any socket dependencies, including EXPIRE, PEXPIRE, TTL, PTTL, PERSIST, and SET EX/PX.
- `include/server/client_handler.h` and `src/server/client_handler.cpp` own each client socket, buffer fragmented input, execute every complete pipelined command array against the shared database, and send RESP-encoded replies. The acceptor transfers socket ownership to the handler task; rejected connections are closed immediately. A five-minute idle timeout and bounded pending queue prevent unbounded connection retention.
- Database operations and the expiration worker continue to use one mutex for atomic access to values and expiry metadata. Client workers share the database and command executor behavior, while each handler owns its parser, buffers, encoder, and command executor instance.
- `tests/` contains GoogleTest unit/integration coverage and `tests/benchmark/client_benchmark.cpp`, a local sequential-versus-concurrent PING benchmark utility.

WAL compaction/snapshots, Redis databases, and unsupported commands/options are outside this phase. The append-only file can grow without bound and there is no replication or multi-process file locking. The `wal_path` setting is relative to the process working directory.

For persistent mutations, the request path is:

```text
Client Command → Command Executor → Database/WAL Coordination
              → WAL Append → Durability Confirmation → Client Response
```
