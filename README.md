# MiniRedis

MiniRedis is a small, Redis-compatible persistent key-value database project being built from scratch in C++20. This initial phase establishes the Windows/MSVC project structure, build system, console logger, and application startup only.

## Technology stack

- C++20
- CMake
- MSVC on Windows 10/11
- GoogleTest for unit tests
- Winsock2 is planned for a future networking phase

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

The application prints its banner, version, default server port, and startup message, then exits. It does not start a server.

## Tests

```powershell
ctest --test-dir build -C Debug --output-on-failure
```

## Current implementation status

Implemented: project/build foundation, configuration-file loading, console logging, a sequential localhost TCP echo server, graceful Ctrl+C shutdown, and GoogleTest unit/integration tests.

Not implemented: Redis commands, RESP parsing, concurrent client handling, and persistence. The server binds to `127.0.0.1`; client connections are handled sequentially.

The server reads `config/server.conf` relative to the working directory. Start it from the project root:

```powershell
.\build\Debug\miniredis.exe
```

In another PowerShell terminal, send a newline-terminated message:

```powershell
$client = [System.Net.Sockets.TcpClient]::new("127.0.0.1", 6379)
$stream = $client.GetStream()
$writer = [System.IO.StreamWriter]::new($stream)
$writer.AutoFlush = $true
$reader = [System.IO.StreamReader]::new($stream)
$writer.WriteLine("Hello MiniRedis")
$reader.ReadLine()
$client.Close()
```
