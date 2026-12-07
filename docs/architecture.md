# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` loads configuration, prints the application identity and listening address, initializes logging, and runs the server until shutdown is requested.
- `include/server/config.h` contains the default server settings; `src/server/config.cpp` loads and validates the key/value settings in `config/server.conf`.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `include/server/tcp_server.h` and `src/server/tcp_server.cpp` own Winsock initialization, the listening socket, active-client limit, and accept loop. The accept thread polls for shutdown, then stops accepting before shutting down client work.
- `include/server/thread_pool.h` and `src/server/thread_pool.cpp` provide a fixed-size worker pool with a bounded pending-task queue. Submission fails when stopping or full. Shutdown rejects new work, drains queued tasks, notifies workers, and joins them.
- `main` waits for the server acceptor and client pool to stop, then shuts down the database expiration worker before the TCP server releases Winsock resources.
- `include/protocol/resp_types.h` represents RESP2 simple strings, errors, integers, bulk strings, arrays, and null arrays.
- `include/protocol/resp_parser.h` and `src/protocol/resp_parser.cpp` parse one RESP value incrementally, distinguishing incomplete input from malformed input and enforcing message, string, array, line, and nesting limits.
- `include/protocol/resp_encoder.h` and `src/protocol/resp_encoder.cpp` encode RESP2 values independently of Winsock.
- `include/database/hash_store.h` and `src/database/hash_store.cpp` store string keys and values in an `unordered_map`. `Database` owns separate expiration metadata keyed by the same strings and uses `steady_clock` deadlines.
- `Database` protects the value store and expiration metadata with one mutex. The expiration worker uses that same mutex while scanning only the expiration metadata; database operations also lazily remove an expired key before reporting it. Its condition variable wakes the worker for orderly shutdown, and destruction joins the worker before releasing database state. Its scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` (100 ms by default).
- `include/database/command_executor.h` and `src/database/command_executor.cpp` validate and execute the supported commands without any socket dependencies, including EXPIRE, PEXPIRE, TTL, PTTL, PERSIST, and SET EX/PX.
- `include/server/client_handler.h` and `src/server/client_handler.cpp` own each client socket, buffer fragmented input, execute every complete pipelined command array against the shared database, and send RESP-encoded replies. The acceptor transfers socket ownership to the handler task; rejected connections are closed immediately. A five-minute idle timeout and bounded pending queue prevent unbounded connection retention.
- Database operations and the expiration worker continue to use one mutex for atomic access to values and expiry metadata. Client workers share the database and command executor behavior, while each handler owns its parser, buffers, encoder, and command executor instance.
- `tests/` contains GoogleTest unit/integration coverage and `tests/benchmark/client_benchmark.cpp`, a local sequential-versus-concurrent PING benchmark utility.

Disk persistence, Redis databases, and unsupported commands/options are outside this phase. Expiration deadlines exist only for the lifetime of the process.
