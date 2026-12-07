# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` loads configuration, prints the application identity and listening address, initializes logging, and runs the server until shutdown is requested.
- `include/server/config.h` contains the default server settings; `src/server/config.cpp` loads and validates the key/value settings in `config/server.conf`.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `include/server/tcp_server.h` and `src/server/tcp_server.cpp` own Winsock initialization and the listening socket. The sequential accept loop polls for shutdown and closes the listening socket on its own thread.
- `include/server/client_handler.h` and `src/server/client_handler.cpp` own each client socket, assemble newline-delimited messages from the TCP byte stream, and send complete echo responses.
- `tests/` contains the separate GoogleTest target, including localhost socket integration tests.

RESP parsing, Redis command execution, concurrent client handling, and persistence are intentionally outside this phase.
