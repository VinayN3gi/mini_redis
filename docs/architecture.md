# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` loads configuration, prints the application identity and listening address, initializes logging, and runs the server until shutdown is requested.
- `include/server/config.h` contains the default server settings; `src/server/config.cpp` loads and validates the key/value settings in `config/server.conf`.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `include/server/tcp_server.h` and `src/server/tcp_server.cpp` own Winsock initialization and the listening socket. The sequential accept loop polls for shutdown and closes the listening socket on its own thread.
- `include/protocol/resp_types.h` represents RESP2 simple strings, errors, integers, bulk strings, arrays, and null arrays.
- `include/protocol/resp_parser.h` and `src/protocol/resp_parser.cpp` parse one RESP value incrementally, distinguishing incomplete input from malformed input and enforcing message, string, array, line, and nesting limits.
- `include/protocol/resp_encoder.h` and `src/protocol/resp_encoder.cpp` encode RESP2 values independently of Winsock.
- `include/server/client_handler.h` and `src/server/client_handler.cpp` own each client socket, buffer fragmented input, process all complete pipelined command arrays, and send RESP-encoded temporary acknowledgements.
- `tests/` contains the separate GoogleTest target, including parser/encoder unit tests and localhost socket integration tests.

Redis command semantics, concurrent client handling, and persistence are intentionally outside this phase.
