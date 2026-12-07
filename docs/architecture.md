# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` loads configuration, prints the application identity and listening address, initializes logging, and runs the server until shutdown is requested.
- `include/server/config.h` contains the default server settings; `src/server/config.cpp` loads and validates the key/value settings in `config/server.conf`.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `include/server/tcp_server.h` and `src/server/tcp_server.cpp` own Winsock initialization and the listening socket. The sequential accept loop polls for shutdown and closes the listening socket on its own thread.
- `include/protocol/resp_types.h` represents RESP2 simple strings, errors, integers, bulk strings, arrays, and null arrays.
- `include/protocol/resp_parser.h` and `src/protocol/resp_parser.cpp` parse one RESP value incrementally, distinguishing incomplete input from malformed input and enforcing message, string, array, line, and nesting limits.
- `include/protocol/resp_encoder.h` and `src/protocol/resp_encoder.cpp` encode RESP2 values independently of Winsock.
- `include/database/hash_store.h` and `src/database/hash_store.cpp` store string keys and values in an `unordered_map`. `Database` owns separate expiration metadata keyed by the same strings and uses `steady_clock` deadlines.
- `Database` protects the value store and expiration metadata with one mutex. The expiration worker uses that same mutex while scanning only the expiration metadata; database operations also lazily remove an expired key before reporting it. Its condition variable wakes the worker for orderly shutdown, and destruction joins the worker before releasing database state. Its scan interval is configurable with `expiration_cleanup_interval_ms` in `config/server.conf` (100 ms by default).
- `include/database/command_executor.h` and `src/database/command_executor.cpp` validate and execute the supported commands without any socket dependencies, including EXPIRE, PEXPIRE, TTL, PTTL, PERSIST, and SET EX/PX.
- `include/server/client_handler.h` and `src/server/client_handler.cpp` own each client socket, buffer fragmented input, execute every complete pipelined command array against the shared database, and send RESP-encoded replies.
- `tests/` contains the separate GoogleTest target, including database, command executor, parser/encoder, and localhost integration tests.

Disk persistence, concurrent client handling, Redis databases, and unsupported commands/options are outside this phase. Expiration deadlines exist only for the lifetime of the process.
