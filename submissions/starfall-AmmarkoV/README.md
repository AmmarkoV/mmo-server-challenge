# Starfall

**A meadow at night, shared by everyone.** You are a wanderer with a lantern. Forage the grass and turn up
pebbles, fireflies, moonpetals and starshards, and if you are very lucky a comet pearl or a fallen star. Every
minute the sky opens somewhere new and stars rain into one patch of the meadow: **the starfall**. Follow it,
find the crowd, talk to them, show off what you found.

| | |
|---|---|
| **Language** | C11 (gcc 13, `-O3 -march=native -flto`, `-ffp-contract=off`) |
| **Game transport** | Plain Linux UDP sockets: `recvmmsg`, `sendmmsg` + UDP GSO, one receive thread per port |
| **Batch kernels** | SIMD: AVX-512 on the official Ice Lake box, AVX2 elsewhere, checked bit for bit against a scalar reference at build time |
| **HTTP side** | [AmmarServer](https://github.com/AmmarkoV/AmmarServer) in API mode (pinned commit), serving the live **observatory** |
| **Dependencies** | `build-essential cmake git ca-certificates`, nothing else |

## How to play

Open the client (served by the challenge's bridge) and type a name, or go to `/?name=YourName` to skip the
form.

| | |
|---|---|
| **WASD / arrows** | wander |
| **Space** (or F) | forage (the core USE, once a second) |
| **Enter** | say something to everyone within 150 units |
| **1 – 6** | emote ♥ ! ? ♪ ☺ ✿ over your head |
| **Mouse wheel** | zoom |
| **Phones** | thumb stick bottom-left, forage button bottom-right |

What you find is the core USE outcome: pebble (1), firefly (5), moonpetal (25), starshard (100),
**comet pearl** (1,000), **fallen star** (10,000), rolled from the published odds in `data/core.json`. Your
stardust is the running total. A comet pearl or a fallen star makes a star shine over your head for 3 s,
so everyone nearby sees it, and a fallen star goes out to the whole server in the feed. The leaderboard of
the ten brightest collections is sent to everyone every 5 s. An arrow at the edge of the screen and the
minimap always point at the starfall.

## The observatory (AmmarServer)

The game itself is UDP, and browsers reach it through the WebSocket bridge. Alongside it, the server runs
AmmarServer in API mode on `HTTP_PORT` (default `PORT + 1000`, so **8000**), with the world seen from the
outside:

| | |
|---|---|
| `GET /` | a live heat map of where everyone is, the starfall, the leaderboard and the server's own numbers |
| `GET /world.json` | a 100 × 100 density map, the starfall, the leaderboard |
| `GET /stats.json` | tick time, fan-out time, late ticks, MB/s and bytes per player per second, datagrams in/out, drops |
| `GET /health` | `ok` |

API mode answers every request from one event loop thread and one C callback (`src/http.c`). The tick thread
publishes a snapshot once a second under a mutex that it holds only for a `memcpy`, so watching the
observatory cannot slow a tick down. If the port can't be bound, the game runs without it.

## Architecture

```
 16 x udp-rx thread (one per port)       tick thread (20 Hz)                     fan-out workers (one per CPU)
 ───────────────────────────────         ─────────────────────────────           ───────────────────────────────
 recvmmsg 64 at a time                   1. move the starfall (seeded path)      take 32 viewers at a time from
 cookie handshake (SipHash, stateless)   2. drain the inboxes: joins, MOVE,      one atomic counter:
 acks, reliable reordering                  USE, LAYER, chat, emotes, leaves       AOI filter (SIMD) per grid row
 parse frames -> 150-byte events         3. move everyone (SIMD)                   enter / leave diff (stamps)
 rate limits, 5 s idle timeout           4. grid: cells (SIMD), counting sort,     INFO / LEAVE / CHAT (reliable)
 ── inbox (mutex, once per pass) ──>        records encoded once, in cell order    STATE (SIMD copies) + TICK_END
                                         5. fan-out ──────────────────────────>    pack 1,400-byte segments
                                                                                   sendmmsg + UDP_SEGMENT (GSO)
```

- **No locks between a datagram and its answer**, except the inbox. A session's receive side (acks, reordering,
  rate limits) belongs to its port's receive thread, its send side (the reliable queue, packing) to whichever
  fan-out worker builds it this tick, and the two exchange three atomics: the ack to put in our headers, the
  highest ack the client sent, and a kill flag. A receive thread forgets a session before telling the tick
  thread to free it, so neither side ever holds a pointer the other has freed.
- **Struct-of-arrays world.** Positions, directions, ids and flags are flat arrays by slot. Each tick a
  counting sort over the 400 × 400 grid of 25-unit cells lays out positions, ids, the far-ring flag and the
  13-byte STATE record (encoded once, padded to 16) in cell order. A viewer's scan then reads memory in order
  and touches nothing else but one stamp per neighbour in range.
- **Incremental visibility.** Each worker keeps a stamp per slot (`generation << 32 | id`). Last tick's
  visible list is stamped "was", the scan restamps whoever is still in view "kept", and whoever is left with
  "was" gets a LEAVE. There are no hash maps and no sorting, and a reused slot can't be confused with its
  previous owner because the id is in the stamp. 150 units to enter, 155 to stay, so there's no flicker.
- **Distance tiers.** Within 50 units a record goes every tick. From 50 to 155 it goes on the target's 5 Hz
  turn, staggered by id (`(tick + id) % 4 == 0`) so every tick carries a quarter of the far ring. New arrivals
  get a record (and an INFO) immediately.
- **One buffer per client per tick, one syscall per 32 clients.** A client's reliable messages (new ones,
  and any unacked for 5 ticks) and its STATE / TICK_END frames are packed into 1,400-byte segments of one
  buffer, with STATE split by record to fill each datagram. The kernel cuts that buffer into datagrams itself
  (`UDP_SEGMENT`), and `sendmmsg` sends 32 clients of a port per call. If a kernel or NIC refuses GSO, the
  server notices on the first refusal and sends datagrams one by one from then on.
- **The tick is a deadline, not a sleep.** `clock_nanosleep(TIMER_ABSTIME)` to the next 50 ms mark, so a slow
  tick doesn't push every later one back.
- **Spawns are spread over the whole meadow.** Wanderers wake up anywhere, so the crowds that form are made of
  players who went to the starfall on purpose.

## SIMD

Every batched per-player pass is SIMD (`src/simd.h`), built for what `-march=native` finds on the box:

| Kernel | What it does | AVX-512 | AVX2 |
|---|---|---|---|
| `simd_move` | everyone's step: `clamp(x + 5·dx, 0, 10000)` | 16 players, masked tail | 8 players |
| `simd_cells` | everyone's grid cell: `min(⌊y/25⌋, 399)·400 + min(⌊x/25⌋, 399)` | 16 | 8 |
| `simd_within` | the AOI filter over a grid row segment: `(x−vx)² + (y−vy)² ≤ 155²`, survivors packed in order | masked loads + `compressstore` | `movemask` + a 256-entry `permutevar8x32` left-pack table |
| `simd_copy_records` | STATE records into the datagram, one 16-byte load/store each | SSE2 | SSE2 |

The bots recompute every position in f32 and judge visibility on float comparisons, so a SIMD path is only
correct if it does the very same IEEE operations as the scalar one. It must never use a fused multiply-add
(the build uses `-ffp-contract=off`, which intrinsics respect) or a reciprocal estimate. **`build.sh` checks
this on the box that will run the server.** It builds `src/simd_selftest.c` with the server's own flags, runs
every kernel against the scalar reference on random crowds, points exactly on the 150 / 155 boundaries, world
edges and cell edges, and compares bit for bit. If the AVX-512 path disagrees in a single bit it falls back
to AVX2, then to scalar. The startup line says which path the server got.

## Measurements so far

These are from a desktop i7-8700 (6 cores / 12 threads, AVX2) with the server and `tide-bot` on the same
machine over loopback. Read them as a floor, not a score: the bots took a large share of the CPUs, and on
loopback every `sendmmsg` also pays for the receiving side's kernel work.

| Run | Result |
|---|---|
| `--mode check` (200 bots, 120 s) | **CONFORMANT**, every core check passed, tick jitter p99 2 ms |
| `--mode ramp` (2,000 a step) | 2,000 / 4,000 / 6,000 pass, 8,000 fails on tick jitter (p95 52 ms), **6,500 passes** (100% of 4.1 M visibility checks) |
| `--mode hold --count 6000 --warmup instant` | **PASS**: 100% of 5.3 M visibility checks, 0 wrong of 10.8 M moves |

The server logs where its fan-out time goes every 5 s (`cpu scan / pack / send`, summed over the workers).
At 6,000 players locally it was about 45 / 7 / 115 ms of CPU per tick, so the kernel's send path dominates.

## Files

| | |
|---|---|
| `src/starfall.h` | the shared constants, the wire writers, sessions, events |
| `src/net.c` | the UDP transport: handshake, reliable lane, receive threads, the packer, `sendmmsg` + GSO |
| `src/game.c` | the world, the tick loop, the grid, the fan-out and its worker pool |
| `src/simd.h` | the SIMD batch kernels and their scalar references |
| `src/simd_selftest.c` | the bit-exactness check `build.sh` runs |
| `src/http.c` | AmmarServer: the observatory |
| `src/main.c` | configuration from the environment |
| `web/index.html` | the browser client (one file, Canvas 2D, no build step) |

## Running it

```bash
sudo ./install.sh                          # build-essential cmake git ca-certificates
./build.sh                                 # fetches AmmarServer at its pinned commit, builds build/starfall
HOTSPOT_SEED=42 PORT=7000 ./run.sh         # UDP 7000-7015, observatory on http://localhost:8000/
```

`run.sh` also honours `WORKERS` (fan-out threads, default the number of CPUs) and `HTTP_PORT` (`0` turns the
observatory off). `build.sh` honours `AMMARSERVER_SRC=/path/to/AmmarServer` to build against a local
checkout instead of the pinned commit; CI and the scoring box set neither.

There is no terrain map: Starfall is an open meadow (every cell layer 0), so `LAYER` to anything but 0 gets
`REJECT(0x04, 16)`.

## Extension messages

| Dir | Op | Name | Payload |
|---|---|---|---|
| C→S | `0xA8` | CHAT | `str text` (1–120 bytes, no control characters, one per 2 s) |
| C→S | `0xA9` | EMOTE | `u8 emote` (1–6, shown for 2 s) |
| S→C | `0xA3` | CHAT | `u32 fromId, str text`, to everyone within 150 units of the speaker |
| S→C | `0xA4` | FEED | `u8 type, u32 id, str name, u16 outcome`, to everyone: `1` fallen star found, `3` the starfall moved |
| S→C | `0xA5` | BOARD | `u8 n, n × (u32 id, u64 balance, str name)`, to everyone every 5 s and on join |

**`flags` byte** (STATE and TICK_END): bits 0–2 lantern colour, bit 3 foraging (for 10 ticks after a USE),
bits 4–6 the emote showing (`7` = the star of a comet pearl or fallen star).

Bots get exactly what humans get, from the same code path: there is no notion of a bot anywhere in the server.
