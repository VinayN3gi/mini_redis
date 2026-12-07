# Architecture

The initial project keeps the executable entry point, server configuration, and reusable logging utility separate:

- `src/main.cpp` creates the default configuration, prints the application identity and server port, initializes logging, and exits.
- `include/server/config.h` contains the default server settings. `config/server.conf` is a sample reference file and is not parsed yet.
- `include/utils/logger.h` and `src/utils/logger.cpp` provide a synchronized console logger with severity filtering and timestamps.
- `tests/` contains the separate GoogleTest target.

Networking, Redis protocol handling, command execution, and persistence are intentionally outside this phase.
