# Garbage Collection Visualizer

[![CI](https://github.com/Aditya-0x/Garbage-Collection-Visualizer/actions/workflows/ci.yml/badge.svg)](https://github.com/Aditya-0x/Garbage-Collection-Visualizer/actions/workflows/ci.yml)

An interactive, visual demonstration of three core memory management / garbage collection strategies, powered by a cross-platform C HTTP backend and an HTML5 Canvas frontend.

- **Live Demo (Vercel):** https://garbage-collection-visualizer.vercel.app
- **Backend Health (Render):** https://gc-visualizer-backend.onrender.com/health

> **Note:** The hosted C backend runs on Render's free tier and sleeps after 15 minutes of inactivity. On a cold start, the frontend automatically retries `/health` and shows a wake-up status (~30–60s).

## Features

- **Reference Counting:** Visualizes immediate deallocation when reference counts reach zero, and demonstrates how cyclic references cause permanent memory leaks.
- **Mark & Sweep:** Animates the tracing garbage collector step-by-step. Starting from root nodes, it marks reachable objects (`gray` → `black`) and sweeps unreachable (`white`) objects, resolving cycles cleanly.
- **Generational Collection:** Dual-zone (young / old generation) visualizer. Watch objects survive minor GCs, promote after surviving 3 collections, and get reclaimed during major GCs.
- **Performance Simulation:** Adjust allocation rate and object lifetime sliders to compare simulated latency, throughput, and memory overhead across strategies.
- **Live OS-Level Analytics:** Streams real process RSS (MB) and page faults from the C backend to the header monitor (allocating real backing payloads per object so memory rises and drops visibly).
- **Per-Session Isolation:** Each browser tab gets its own isolated heap (`?sid=...` with LRU eviction), so concurrent visitors don't overwrite each other's graphs.

## Architecture

```mermaid
flowchart LR
    U["Browser (HTML5 Canvas + JS)"]
    V["Vercel (Static Frontend)"]
    R["Render (Docker / Alpine)"]
    C["gc_server.c (POSIX / Winsock2)"]
    OS["OS Stats (/proc/self/statm + getrusage | Windows psapi)"]

    V -->|serves index.html & styles.css| U
    U -->|REST API + ?sid=...| R
    R --> C
    C --> OS
```

1. **C Backend ([gc_server.c](gc_server.c)):** Implements all three GC engines natively and exposes a JSON REST API over raw sockets:
   - **Linux / Docker:** POSIX sockets + real RSS from `/proc/self/statm` and page faults from `getrusage(RUSAGE_SELF)`.
   - **Windows:** Winsock2 + real Working Set RSS and page fault counts via `GetProcessMemoryInfo` (`psapi`).
   - Configurable via environment variables (`PORT`, `GC_PAYLOAD_KB`, `GC_MAX_SESSIONS`).
2. **Web Frontend ([index.html](index.html), [styles.css](styles.css)):** Vanilla HTML, CSS (glassmorphism), and JS (HTML5 Canvas). Auto-targets `http://localhost:8080` locally and `https://gc-visualizer-backend.onrender.com` when deployed, with cold-start retries.

## API Endpoints

| Method | Path | Description |
| :--- | :--- | :--- |
| `GET` | `/health` | Health check + live OS RSS and page faults |
| `GET` | `/state/rc`, `/state/ms`, `/state/gen` | Current heap state for each strategy |
| `POST` | `/rc/alloc`, `/rc/addref`, `/rc/dropref`, `/rc/cycle`, `/rc/reset` | Reference Counting actions |
| `POST` | `/ms/alloc`, `/ms/connect`, `/ms/disconnect`, `/ms/gc/step`, `/ms/reset` | Mark & Sweep actions |
| `POST` | `/gen/alloc`, `/gen/minor`, `/gen/major`, `/gen/reset` | Generational GC actions |

Pass `?sid=<id>` (or header `X-Session-Id`) to isolate state per client; omitting it uses the `"default"` session.

## Getting Started

### Windows

One-click build, start backend, and open the UI:

```bat
.\launch.bat
```

Or build and start the backend manually:

```bat
.\build_and_run.bat
```

Or compile directly with MinGW GCC:

```bash
gcc -Wall -O2 gc_server.c -o gc_server.exe -lws2_32 -lpsapi
.\gc_server.exe
```

Then open `index.html` in your browser (`start index.html`).

### Linux / macOS

```bash
make
./gc_server
```

Then open `index.html` in your browser. *(On macOS, OS stats return `0` since `/proc/self/statm` is Linux-specific.)*

### Docker

```bash
docker build -t gc-visualizer-backend .
docker run --rm -p 10000:10000 gc-visualizer-backend
```

## Cloud Deployment & CI/CD

- **Frontend (Vercel):** Auto-deploys `index.html` and `styles.css` on every push to `main`.
- **Backend (Render Blueprint):** Auto-deploys the root [Dockerfile](Dockerfile) via [render.yaml](render.yaml) on every push to `main` (`healthCheckPath: /health`, `plan: free`, `GC_PAYLOAD_KB=512`, `GC_MAX_SESSIONS=8`).
- **CI (GitHub Actions):** [.github/workflows/ci.yml](.github/workflows/ci.yml) runs on pushes and pull requests to `main`:
  - Compiles `gc_server.c` on Linux (`ubuntu-latest`) and Windows (`windows-latest`).
  - Runs an end-to-end API smoke test (health, CORS/PNA headers, session isolation, LRU eviction, RC/MS/Gen flows, Linux OS telemetry, 404 checks).
  - Validates the inline JavaScript in `index.html` with `node --check`.
  - Builds and health-checks the Alpine Docker container.

### Environment Variables

| Variable | Default (Windows / Linux) | Docker / Render | Description |
| :--- | :---: | :---: | :--- |
| `PORT` | `8080` | `10000` (Render injects automatically) | Listening TCP port |
| `GC_PAYLOAD_KB` | `5120` / `512` | `512` | Backing payload allocated per live object (KB) |
| `GC_MAX_SESSIONS` | `16` / `8` | `8` | Max concurrent LRU visitor sessions (`1..32`) |

If you fork this repo and Render assigns a different service URL, update `RENDER_API` in [index.html](index.html) and push so Vercel redeploys.

## How to Interact

- Switch between strategies using the top tabs (**Reference Counting**, **Mark & Sweep**, **Generational**, **Performance**).
- **Allocate** objects and **connect/disconnect** or **add/drop references** to observe heap behavior.
- Click **GC Step** in Mark & Sweep to step through marking (`gray` → `black`) and sweeping (`white`).
- Click **Create cycle** in Reference Counting to observe cyclic leaks.
- Watch **Process RAM** and **Page Faults** in the top-right header update in real time from the C process.

## License

MIT License
