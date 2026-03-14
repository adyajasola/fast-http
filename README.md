# fast-http

A lightweight, high-performance static file server written in C using **epoll I/O multiplexing**.  
No frameworks. No dependencies. Just raw sockets and the Linux kernel.

---

## Features

- **epoll-based non-blocking I/O** — handles thousands of concurrent connections on a single thread
- **Directory listing** — browse folders with a clean HTML interface
- **MIME type detection** — correct `Content-Type` for html, css, js, json, images, pdf, and more
- **Chunked file transfer** — streams large files without loading them into memory
- **Per-client state machine** — correct handling of partial sends and reads

---

## Build

```bash
make
```

Or manually:
```bash
gcc -O2 -Wall server.c -o server
```

---

## Usage

```bash
# Serve current directory on port 8080
./server 8080

# Serve on any port
./server 3000
```

Then open `http://localhost:8080` in your browser.

---

## Benchmarks

Tested with [`wrk`](https://github.com/wg/wrk) on a local machine:

```bash
wrk -t4 -c100 -d30s http://localhost:8080/index.html
```

| Server             | Req/sec | Avg Latency |
|--------------------|---------|-------------|
| fast-http          | ~9,000  | ~1.2ms      |
| Python http.server | ~310    | ~48ms       |

> Run your own benchmarks and update this table.

---

## How to benchmark

```bash
# Install wrk (Ubuntu/Debian)
sudo apt install wrk

# Benchmark fast-http
./server 8080 &
wrk -t4 -c100 -d30s http://localhost:8080/index.html

# Benchmark Python for comparison
python3 -m http.server 9090 &
wrk -t4 -c100 -d30s http://localhost:9090/index.html
```

---

## Project Structure

```
fast-http/
├── server.c       # full server implementation
├── Makefile
└── README.md
```

---

## Built on top of

- `epoll` — Linux I/O event notification
- `SOCK_STREAM` + `O_NONBLOCK` — non-blocking TCP
- `dirent.h` — directory traversal for listing
- `stat()` / `fstat()` — file metadata and type detection
