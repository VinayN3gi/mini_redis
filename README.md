# MiniRedis

MiniRedis is a small Redis-compatible database being built from scratch in C++20. The current phase implements RESP2 parsing and encoding over the existing sequential Winsock server; database commands and persistence are not implemented yet.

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

Implemented: project/build foundation, configuration-file loading, console logging, a sequential localhost TCP server, RESP2 parsing/encoding, graceful Ctrl+C shutdown, and GoogleTest unit/integration tests.

Not implemented: Redis command semantics, concurrent client handling, and persistence. Each valid command request currently receives the temporary RESP simple string `+COMMAND RECEIVED`. RESP messages are limited to 64 MiB, arrays to 100,000 elements, and nesting to 64 levels. The server binds to `127.0.0.1`; clients are handled sequentially.

The server reads `config/server.conf` relative to the working directory. Start it from the project root:

```powershell
.\build\Debug\miniredis.exe
```

In another PowerShell terminal, send a RESP2 `PING` array:

```powershell
$client = [System.Net.Sockets.TcpClient]::new("127.0.0.1", 6379)
$stream = $client.GetStream()
$reader = [System.IO.StreamReader]::new($stream)
$request = [System.Text.Encoding]::ASCII.GetBytes("*1`r`n`$4`r`nPING`r`n")
$stream.Write($request, 0, $request.Length)
$reader.ReadLine()
$client.Close()
```

Expected temporary response: `+COMMAND RECEIVED`.

### redis-cli protocol check

With `redis-cli` installed in WSL2 or another environment that can reach the Windows localhost listener, try:

```sh
redis-cli -h 127.0.0.1 -p 6379 PING
```

This verifies RESP2 connectivity only. MiniRedis does not implement Redis command semantics yet, so the response will be `COMMAND RECEIVED`, not Redis's `PONG`.
